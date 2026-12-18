# Native Compute P3: Standalone GFX11 MEC Native Blit Engine

**Status:** Offline-verified foundation (`kKextBuild=36`, zero kernel changes, zero GPU submissions, zero live system edits).
**Module:** `src/nmplugin/nvmtl_pm4_gfx11_blit.{h,c}`
**Tests:** `tests/test_native_blit.c` (`make check-native-blit-compile test-native-blit`)

## 1. Purpose

Mixed Metal command buffers that combine `MTLBlitCommandEncoder` (`copyFromBuffer:` / `fillBuffer:`) with `MTLComputeCommandEncoder` currently fall back to RADV. Native Compute P3 provides a standalone, pure-C11 (`-Wall -Wextra -Werror`) GFX11 MEC (`IP_COMPUTE`) CP-DMA blit PM4 encoder, coherence planner, and strict CP packet-walk validator so `NVMTLObjects.m` can wire buffer blits directly onto the existing `IP_COMPUTE` async ring once P2 (`T#`/`S#`) merges.

## 2. GFX11 MEC Hardware Contract (Verified Against `mesa-min`)

Every opcode, bitfield shift, chunking limit, alignment rule, and cache-coherency barrier in `nvmtl_pm4_gfx11_blit.{h,c}` was verified directly against the Mesa GFX11 reference tree (`mesa-min`):

### 2.1 `PKT3_DMA_DATA` (`0x50`) MEC Layout

- **Opcode & Header:** `PKT3_DMA_DATA = 0x50` (`src/amd/common/sid.h:201`, `src/amd/packets/pm4_it_opcodes_gfx11.h:48`). Packet length is 7 dwords total: `PKT3(0x50, 5, 0) = 0xC0055000` (count field `5` = 6 payload dwords, `predicating = 0`, `src/amd/vulkan/radv_cp_dma.c:85`).
- **Word 1 (`dma_header`) — MEC vs PFP/ME Critical Difference:**
  - Verified from `src/amd/packets/cp_pm4_table_data_gfx11.json` (`pm4_packets.mec.DMA_DATA`) and generated `build/src/amd/common/amd_cp_packets_gfx11.h:3582-3611`:
    - `SRC_CACHE_POLICY`: bits `[14:13]` (`0=LRU`, `1=STREAM`, `2=NOA`, `3=BYPASS`)
    - `DST_SEL`: bits `[21:20]` (`0=DST_ADDR_USING_DAS`, `1=GDS`, `2=DST_NOWHERE`, `3=DST_ADDR_USING_L2`)
    - `DST_CACHE_POLICY`: bits `[26:25]` (`0=LRU`, `1=STREAM`, `2=NOA`, `3=BYPASS`)
    - `SRC_SEL`: bits `[30:29]` (`0=SRC_ADDR_USING_SAS`, `1=GDS`, `2=DATA`, `3=SRC_ADDR_USING_L2`)
  - **CRITICAL MEC RULE (`CP_SYNC`):** On GFX/PFP/ME (`amd_cp_packets_gfx11.h:545`), word 1 bit `31` is `S_501_CP_SYNC`. On **MEC (`IP_COMPUTE`)**, bit `31` is **`reserved66`** — MEC executes `DMA_DATA` synchronously by design (`src/amd/vulkan/radv_cp_dma.c:67-69`: *"Sync flags. Only present for PFP/ME. MEC always sync."* and `src/gallium/drivers/radeonsi/si_cp_dma.c:58-60`). Therefore:
    - Our MEC encoder **never** sets bit `31` (`NVMTL_DMA_W1_PFP_CP_SYNC_BIT`) or PFP `ENGINE_SEL` bit `0`.
    - Our strict MEC IB validator **rejects** any `PKT3_DMA_DATA` packet with bit `31` or any other reserved word 1 bit set.
  - Reference-only opcode: `PKT3_DMA_DATA_FILL_MULTI = 0x9A` (`pm4_it_opcodes_gfx11.h:70`, `amd_cp_packets_gfx11.h:3648-3675`) is documented for completeness and not emitted by the linear buffer blit path.
- **Words 2..5:** `SRC_ADDR_LO_OR_DATA`, `SRC_ADDR_HI`, `DST_ADDR_LO`, `DST_ADDR_HI` (`amd_cp_packets_gfx11.h:3612-3615`). For fills (`SRC_SEL = DATA`), `SRC_ADDR_LO_OR_DATA = (uint32_t)val * 0x01010101u` and `SRC_ADDR_HI = 0`.
- **Word 6 (`command`):** Verified from `amd_cp_packets_gfx11.h:3616-3646`:
  - `BYTE_COUNT`: bits `[25:0]` (`0x03FFFFFF`)
  - `SAS`: bit `26` (`0=MEMORY`, `1=reserved` on MEC)
  - `DAS`: bit `27` (`0=MEMORY`, `1=reserved` on MEC)
  - `SAIC`: bit `28` (`0=INCREMENT`, `1=NO_INCREMENT`)
  - `DAIC`: bit `29` (`0=INCREMENT`, `1=NO_INCREMENT`)
  - `RAW_WAIT`: bit `30` (valid on MEC; serializes a DMA read against a prior in-flight CP-DMA write, `radv_cp_dma.c:71-72`)
  - `DIS_WC` / `DISABLE_WR_CONFIRM`: bit `31` (`0` for normal copies/fills; `1` is prefetch-only)

### 2.2 GFX11 Max Transfer Size & Chunking

Although `S_506_BYTE_COUNT` is a 26-bit field on GFX9+, **Mesa caps GFX11+ CP-DMA at `32767 & ~(32 - 1) = 32736` bytes per packet**:
- `src/amd/vulkan/radv_cp_dma.c:32,36-42`:
  ```c
  #define SI_CPDMA_ALIGNMENT 32
  unsigned max = gfx_level >= GFX11 ? 32767 : gfx_level >= GFX9 ? S_506_BYTE_COUNT(~0u) : S_415_BYTE_COUNT(~0u);
  return max & ~(SI_CPDMA_ALIGNMENT - 1); // 32736 bytes
  ```
- `src/gallium/drivers/radeonsi/si_cp_dma.c:24-32`: identical `32767 & ~31 = 32736` cap.

`nvmtl_pm4_gfx11_emit_copy_buffer` and `nvmtl_pm4_gfx11_emit_fill_buffer` automatically split arbitrarily large transfers (e.g. 128 MiB or 256 MiB + 16 B) into `32736`-byte chunks plus a final remainder chunk, setting `S_506_RAW_WAIT(1)` on the first chunk when requested. Because `32736 % 4 == 0`, every chunk of a 4-byte-aligned fill remains 4-byte aligned.

### 2.3 Alignment & Overlap Rules

| Operation | Source/Dest Alignment | Size Alignment | Overlapping Ranges | Mesa Citation |
|---|---|---|---|---|
| **Copy** (`SRC_ADDR_USING_L2` -> `DST_ADDR_USING_L2`) | Arbitrary byte alignment on GFX11 (no Carrizo/Stoney realign WA) | Arbitrary byte length (`0` = clean no-op) | **Fail-closed** (`NVMTL_BLIT_ERR_OVERLAP`, matches Metal `copyFromBuffer:` contract) | `radv_cp_dma.c:258`, `si_cp_dma.c:241`, `radv_meta_buffer.c:382-390` |
| **Fill** (`DATA` -> `DST_ADDR_USING_L2`) | **4-byte aligned `dst_va` required** | **4-byte multiple `size` required** (`0` = clean no-op) | N/A | `radv_cp_dma.c:339` (`assert(va % 4 == 0 && size % 4 == 0)`), `radv_meta_buffer.c:270-271`, `si_cp_dma.c:150` |

Any unaligned `fillBuffer:range:value:` request returns `NVMTL_BLIT_ERR_UNALIGNED` before emitting a single dword, allowing the Metal driver caller to fall back cleanly to RADV.

## 3. L2 / GL0 / GL1 Coherency & Barriers

On GFX11 (`gfx1103` Phoenix), `cp_dma_use_L2` is `true` (`src/amd/common/ac_gpu_info.c:1234-1235`: `gfx_level >= GFX7 && !cp_sdma_ge_use_system_memory_scope`, where `cp_sdma_ge_use_system_memory_scope` is GFX12-only). Both copies and fills route through L2 (`DST_ADDR_USING_L2 = 3`, `SRC_ADDR_USING_L2 = 3`, `radv_cp_dma.c:286-299,350-358`):

1. **Compute -> CP-DMA (`NVMTL_BLIT_FLAG_SYNC_BEFORE_COMPUTE` / `BARRIER_BEFORE_COMPUTE`):**
   - `PKT3_EVENT_WRITE(CS_PARTIAL_FLUSH)` (`0xC0004600, 0x00000407`) — drains in-flight compute waves so all shader writes reach L2 (`ac_barrier.c:289-292`, `amd_cp_packets_gfx11.h:3677-3690`).
   - `PKT3_ACQUIRE_MEM` (`0xC0065800`, word 1 = `0`, word 2 = `0xFFFFFFFF`, word 3 = `0x000000FF` [8-bit MEC `COHER_SIZE_HI`, `ac_cmdbuf_cp.c:417`], word 6 = `0x0A`, word 7 = `GCR_CNTL = 0xC381` [hardware-proven compute ring word: `GLI_INV | GLK_INV | GLV_INV | GL1_INV | GL2_INV | GL2_WB`, `amdgfxregs.h:1194-1250`]).
2. **CP-DMA -> CP-DMA (`NVMTL_BLIT_FLAG_RAW_WAIT`):**
   - Sets `S_506_RAW_WAIT(1)` on the first chunk of a dependent DMA op to prevent a read-after-write hazard with an immediately preceding DMA write (`radv_cp_dma.c:71-72,211`).
3. **CP-DMA -> Compute (`NVMTL_BLIT_FLAG_SYNC_AFTER_COMPUTE` / `BARRIER_AFTER_COMPUTE`):**
   - Because GFX11 CP-DMA writes directly into L2 (`DST_ADDR_USING_L2`), L2 already contains the updated lines. Subsequent compute shaders require L0/L1 invalidation so stale scalar/vector L0 (`GLK_INV | GLV_INV`) and shader-array L1 (`GL1_INV`) lines are refetched from L2 (`ac_barrier.c:86-99`):
     - Default post-blit `GCR_CNTL = 0x0380` (`GLK_INV | GLV_INV | GL1_INV`).
     - Optional full L2 writeback+invalidate (`full_l2_flush = 1` / `NVMTL_BLIT_FLAG_FULL_L2_FLUSH_AFTER`) emits `GCR_CNTL = 0xC381` when host/CPU visibility or full ring sync is also required.

## 4. P0 Zero-Copy Coherence Blueprint (`nvmtl_native_buf_coh.h`)

`nvmtl_pm4_gfx11_blit.{h,c}` integrates cleanly with `src/nmplugin/nvmtl_native_buf_coh.h` without modifying it:

- **`nvmtl_blit_coh_acquire_copy(src_coh, dst_coh, dst_full_overwrite, &res)`:**
  - Acquires VMID B native refs for `src` and `dst` (coalescing to a single ref when `src_coh == dst_coh` for disjoint sub-ranges of the same `MTLBuffer`).
  - If `src` is `NVMTL_COH_RADV`, requests a pre-submit `A -> B` sync-in (`res.src_need_sync_in = 1`).
  - If `dst` is `NVMTL_COH_RADV` and `dst_full_overwrite == 0` (partial range overwrite), requests `A -> B` sync-in so untouched bytes survive; if `dst_full_overwrite == 1` (distinct `src != dst`), marks `dst` as `NVMTL_COH_NATIVE` before acquiring, skipping the redundant `A -> B` copy.
- **`nvmtl_blit_coh_acquire_fill(dst_coh, dst_full_overwrite, &need_sync_in)`:**
  - Same full-overwrite optimization for fills.
- **`nvmtl_blit_coh_release_copy` / `nvmtl_blit_coh_release_fill`:**
  - On retirement, releases `src` with `gpu_wrote = 0` and `dst` with `gpu_wrote = succeeded ? 1 : 0` (leaving `dst` in `NVMTL_COH_NATIVE`), and surfaces deferred BO free signals (`out_free_src`, `out_free_dst`) when `pending_free` was armed while in-flight.

## 5. Offline Validation Results

All tests ran strictly offline on CPU with AddressSanitizer + UndefinedBehaviorSanitizer (`-fsanitize=address,undefined -fno-sanitize-recover=all -Wall -Wextra -Werror`), **0 GPU submissions, 0 live system edits**:

- `nice -n 15 make -j2 check-native-blit-compile` — **PASS** (`nvmtl_pm4_gfx11_blit.c`, C11 strict, 0 warnings).
- `nice -n 15 make -j2 test-native-blit` — **PASS** (`154,225` checks, `0` failures), covering:
  - Exact Mesa bitfield & constant assertions (`0xC0055000`, `0x60300000`, `0x40300000`, `32736`, `0x0380`, `0xC381`, `0xC0004600`/`0x0407`).
  - Copies: `0 B`, unaligned `1 B` / `13 B`, `4 B`, `16 B`, `4 KiB`, `32736 B`, `32737 B`, `1 MiB`, `128 MiB`, `256 MiB + 16 B`, adjacent same-buffer copies.
  - Fills: `0 B`, `4 B`, `64 KiB`, `100 MiB` (`0x00`, `0xA5`, `0xFF`), plus fail-closed `NVMTL_BLIT_ERR_UNALIGNED` on unaligned `dst_va` / `size`.
  - Fail-closed negative cases: overlapping copy ranges, `uint64_t` wraparound, zero VAs, IB overflow atomic rollback, VMID A poison priority over VMID B arena, foreign/OOB ranges.
  - Strict packet-walk validator corruption tests: MEC bit-31 (`CP_SYNC`) rejection, bad `DST_SEL`/`SRC_SEL`, forbidden `SAS`/`DAS`/`SAIC`/`DAIC`/`DIS_WC`, zero/>32736 byte count, unaligned fill in IB, `SET_BASE`/`PFP_SYNC_ME`/`SET_CONTEXT_REG`/PKT0 injection, bad `ACQUIRE_MEM`/`EVENT_WRITE`, truncated/missing tail NOPs.
  - Mixed `blit -> acquire_mem -> compute-ready` IB validation, exact `estimate_dwords == emitted_dwords` parity, and P0 coherence state machine transitions.

> Offline tests validate packet encoding, bounds checking, and state-machine invariants only; real `gfx1103` hardware execution remains gated behind explicit owner approval and subsequent `NVMTLObjects.m` wiring.
