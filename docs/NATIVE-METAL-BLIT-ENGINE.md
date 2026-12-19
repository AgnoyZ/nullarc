# Native Metal Standalone Blit, Texture Copy & Mipmap Engine (Item 187 / P8-2)

Offline, pure-C11 GFX11 MEC (`IP_COMPUTE`) backend for `MTLBlitCommandEncoder`, completely decoupled from Vulkan and RADV.

> **Offline scope notice:** This component is CPU-validated only (ASan + UBSan + strict PM4 packet-walk verifier + pure-C11 CPU reference evaluator). It performs zero IOKit/GPU submissions, leaves `kKextBuild=36` unchanged, and makes zero live system, EFI, AuxKC, or `nvrm610.conf` modifications.

## Overview & Module Scope

- **Header:** `src/nmplugin/nvmtl_native_blit.h`
- **Implementation:** `src/nmplugin/nvmtl_native_blit.c`
- **Offline ASan+UBSan Tests:** `tests/test_native_blit_engine.c`
- **Build Wiring:** `Makefile` (`check-native-blit-compile`, `test-native-blit`) and `src/nmplugin/build.sh`

Design invariants:
- Pure C11 (`-std=c11 -Wall -Wextra -Werror`), zero Vulkan/RADV/ObjC/Metal/IOKit includes, zero dynamic allocations, zero locks.
- Fail-closed atomic IB emission: every operation validates all inputs, bounds, pitches, format compatibility, overlap hazards, and exact IB dword count before writing a single dword. On capacity exhaustion, `ctx->overflow` latches (sticky) and rejects all subsequent emits with `NVMTL_NBLIT_ERR_IB_OVERFLOW` until `nvmtl_nblit_init()` or `nvmtl_nblit_reset()`.
- Structured rejection telemetry separates `rejected_overlap_hazards` (`ERR_OVERLAP`), `rejected_format_mismatch` (`ERR_FORMAT_MISMATCH`), and `rejected_invalid_args` (all other rejections, including IB overflow).

### Coexistence with Native Compute P3 (`nvmtl_pm4_gfx11_blit.*`)

The earlier Native Compute P3 module (`src/nmplugin/nvmtl_pm4_gfx11_blit.h/.c`, `tests/test_native_blit.c`) already defines `nvmtl_native_blit_stats` / `nvmtl_native_blit_stats_reset` and owns the `test_native_blit` binary. To avoid symbol, header, or CI regressions:
- Item 187 introduces `nvmtl_native_blit_ctx`, `nvmtl_native_blit_telemetry`, and the `nvmtl_nblit_*` function namespace in `nvmtl_native_blit.h/.c` so both headers can coexist in the same translation unit and bundle link.
- `tests/test_native_blit.c` is preserved intact; Item 187 adds `tests/test_native_blit_engine.c` and extends `make check-native-blit-compile` and `make test-native-blit` to validate both modules.

## Supported `MTLBlitCommandEncoder` Operations

| Metal Operation | C11 API | GFX11 MEC PM4 Plan | Coherency Barriers |
| --- | --- | --- | --- |
| `fillBuffer:range:value:` | `nvmtl_nblit_fill_buffer` | 4B-aligned `(dst_va, length)`: chunked `PKT3_DMA_DATA` (`0x40300000`, `SRC_SEL=DATA`, `DST_SEL=L2`, `<= 32736 B`/pkt). Unaligned spans: 16-dw compute-fill descriptor + `DISPATCH_DIRECT`. | Aligned: 1 trailing pair (`0xC381`). Unaligned: pre + post pair (`0xC381`). |
| `copyFromBuffer:toBuffer:` | `nvmtl_nblit_copy_buffer` | Chunked `PKT3_DMA_DATA` (`0x60300000`, `L2 -> L2`, `<= 32736 B`/pkt). Same-buffer disjoint copies set `RAW_WAIT` on chunk 0. Overlapping ranges fail closed (`ERR_OVERLAP`). | 1 trailing pair (`0xC381`). |
| `copyFromBuffer:toTexture:` | `nvmtl_nblit_copy_buffer_to_texture` | Linear uncompressed full-width contiguous rows (`dst_x == 0`, `src_bpr == row_bytes == tex_pitch`): direct chunked `PKT3_DMA_DATA` fast-path. All other valid cases (sub-rect, padded, BC, `SW_MODE=24` tiled, non-contiguous): compute-blit dispatch. | Pre + post pair (`0xC381`). |
| `copyFromTexture:toBuffer:` | `nvmtl_nblit_copy_texture_to_buffer` | Symmetric fast-path or compute-blit dispatch. | Pre + post pair (`0xC381`). |
| `copyFromTexture:toTexture:` | `nvmtl_nblit_copy_texture_to_texture` | Compute-blit dispatch with format-class view compatibility, IOSurface multi-plane awareness, and overlap/alias hazard rejection (`ERR_OVERLAP`). | Pre + post pair (`0xC381`). |
| `generateMipmapsForTexture:` | `nvmtl_nblit_generate_mipmaps` | Chained per-slice, per-level (`k -> k+1`) `MIP_GEN` compute dispatches; NPOT `max(1, d >> 1)` and sRGB-linearized box-filter flags. | Exact `CS_PARTIAL_FLUSH + ACQUIRE_MEM (0xC381)` after every pass (`barriers == passes == array_length * (mip_levels - 1)`). |
| `synchronizeResource:` | `nvmtl_nblit_synchronize_resource` | `CS_PARTIAL_FLUSH` + `ACQUIRE_MEM (0xC381)` (10 dwords). | 1 pair (`0xC381`). |
| `optimizeContentsForGPUAccess:` | `nvmtl_nblit_optimize_contents_for_gpu_access` | Standalone `ACQUIRE_MEM (0xC381)` (8 dwords). | 1 standalone (`0xC381`). |
| `optimizeContentsForCPUAccess:` | `nvmtl_nblit_optimize_contents_for_cpu_access` | `CS_PARTIAL_FLUSH` + `ACQUIRE_MEM (0xC3B1)` (`GLM_WB \| GLM_INV \| 0xC381`, 10 dwords). | 1 pair (`0xC3B1`). |

## GFX11 MEC PM4 & Coherency Contract

All packet headers and bitfields are compile-time asserted (`NBLIT_STATIC_ASSERT`) against NullArc's GFX11 (`gfx1103`) MEC conventions:

- **`PKT3_DMA_DATA` (`0xC0055000`, 7 dwords):**
  - Word 1 copy: `0x60300000` (`DST_SEL=3` L2, `SRC_SEL=3` L2).
  - Word 1 fill: `0x40300000` (`DST_SEL=3` L2, `SRC_SEL=2` DATA); `src_hi` must be `0`, `dst_va` and `byte_count` must be 4-byte aligned.
  - Bit 31 (`CP_SYNC`, PFP/ME only) is forbidden on MEC and rejected by the verifier.
  - Word 6 allows only `byte_count[25:0]` and `RAW_WAIT` (bit 30); `SAS/DAS/SAIC/DAIC/DIS_WC` (`0xBC000000`) are forbidden.
  - Single-packet chunk cap is `32736` bytes (`32767 & ~31`, strictly below `(1 << 21) - 4`).
- **`EVENT_WRITE(CS_PARTIAL_FLUSH)` (`0xC0004600`, `0x00000407`, 2 dwords)** paired with **`ACQUIRE_MEM` (`0xC0065800`, 8 dwords: `[0, 0xFFFFFFFF, 0xFF, 0, 0, 0x0A, GCR_CNTL]`)**:
  - `0xC381`: `GLI_INV_ALL | GLK_INV | GLV_INV | GL1_INV | GL2_INV | GL2_WB`.
  - `0xC3B1`: `0xC381 | GLM_WB | GLM_INV` (CPU readback / metadata writeback).
- **Compute Dispatch Triplet (28 dwords):**
  1. `SET_SH_REG` (`0xC0037602`, reg `0x207`, fixed `8 x 8 x 1` thread group, 5 dwords).
  2. `SET_SH_REG` (`0xC0107602`, reg `0x240`, 16-dword `USER_DATA_0..15` descriptor, 18 dwords).
  3. `DISPATCH_DIRECT` (`0xC0031502`, `grid_x, grid_y, grid_z`, Wave32 initiator `0x8045 = CS_EN | FORCE_START_AT_000 | ORDER_MODE | CS_W32_EN`, 5 dwords).
- **IB Tail Terminator:** optional 2-dword `0xFFFF1000, 0xFFFF1000` pair (`nvmtl_nblit_emit_tail_nops`), legal only at the exact end of an IB.

## 16-Dword Compute-Blit Descriptor (`USER_DATA_0..15`)

| Dword | Non-FILL Layout (`BUF_TO_TEX`, `TEX_TO_BUF`, `TEX_TO_TEX`, `MIP_GEN`) | Unaligned `FILL` Layout |
| --- | --- | --- |
| `d0` | `magic[7:0]=0xA7 \| ver[11:8]=1 \| op[15:12] \| src_fmt[23:16] \| dst_fmt[31:24]` | `magic=0xA7 \| ver=1 \| op=FILL(1) \| src_fmt=0 \| dst_fmt=0` |
| `d1` | `width[14:0] \| height[29:15] \| srgb_linear[30] \| rsvd[31]=0` | `fill_length[31:0]` |
| `d2` | `depth_or_array[14:0] \| mip_levels[19:15] \| sample_count[23:20] \| rsvd[31:24]=0` | `fill_length[63:32]` |
| `d3` | `src_x[14:0] \| src_y[29:15] \| rsvd[31:30]=0` | `fill_value[7:0]` (upper bits `0`) |
| `d4` | `dst_x[14:0] \| dst_y[29:15] \| rsvd[31:30]=0` | `0` |
| `d5` | `src_level[4:0] \| src_slice[17:5] \| dst_level[22:18] \| rsvd[31:23]=0` | `0` |
| `d6` | `dst_slice[12:0] \| rsvd[31:13]=0` | `0` |
| `d7`..`d8` | `src_bytes_per_row`, `src_bytes_per_image` | `0`, `0` |
| `d9`..`d10` | `dst_bytes_per_row`, `dst_bytes_per_image` | `0`, `0` |
| `d11`..`d12` | `src_va` (lo, hi) | `0`, `0` |
| `d13`..`d14` | `dst_va` (lo, hi) | `dst_va` (lo, hi) |
| `d15` | `src_sw[4:0] \| dst_sw[9:5] \| src_plane[12:10] \| dst_plane[15:13] \| src_ios[16] \| dst_ios[17] \| srgb_linear[18] \| unaligned_fill[19] \| rsvd[31:20]=0` | `unaligned_fill` (`1 << 19`) |

## Pixel Formats, Tiling & IOSurface Rules

Supported formats (14): `R8Unorm`, `RG8Unorm`, `RGBA8Unorm`, `RGBA8Unorm_sRGB`, `BGRA8Unorm`, `BGRA8Unorm_sRGB`, `RGBA16Float`, `RGBA32Float`, `R32Uint`, `R32Float`, `D32Float`, `BC1_RGBA`, `BC3_RGBA`, `BC7_RGBA`.

- **Texture-to-Texture copy compatibility:** `RGBA8Unorm`, `RGBA8Unorm_sRGB`, `BGRA8Unorm`, and `BGRA8Unorm_sRGB` share `NVMTL_NBLIT_COPY_CLASS_RGBA8` (channel swizzle and sRGB transfer handled by format pair); all other formats copy only within their identical class. Incompatible pairs fail closed with `NVMTL_NBLIT_ERR_FORMAT_MISMATCH`.
- **Mipmap eligibility:** rejects `mip_levels <= 1` (`ERR_MIPMAP`), `D32Float`/`R32Uint`/`BC1`/`BC3`/`BC7` (`ERR_FORMAT`), and MSAA (`ERR_SAMPLE_COUNT`).
- **Linear (`SW_MODE=0`):** VA and row pitch 256-byte aligned (64-byte for IOSurface); auto linear pitch is `align_up(row_bytes_level0, 256)` shared across mip levels; level slot alignment 256 bytes.
- **Tiled (`SW_MODE=24`, `64KB_Z_X`):** VA 64 KiB aligned; explicit `bytes_per_row` forbidden (`0` only); per-level logical pitch `align_up(row_bytes, 256)`; level slot alignment 64 KiB; conservative overlap rejection when two tiled subresources share a backing slot.
- **IOSurface (`NVMTL_BLIT_TEX_IOSURFACE`):** linear only, non-zero `surface_id`, `plane < 4`, explicit `bytes_per_row` (64B aligned), explicit `bytes_per_image` when `array_length > 1` or `mip_levels > 1`, fail-closed same-plane overlapping sub-rect and cross-plane VA alias rejection.

## Strict PM4 Verifier & CPU Reference Evaluator

- **`nvmtl_nblit_verify_ib`:** whitelists only tail NOP pairs, `DMA_DATA`, `EVENT_WRITE (CS_PARTIAL_FLUSH)`, `ACQUIRE_MEM (0xC381/0xC3B1)`, `SET_SH_REG (NUM_THREAD / USER_DATA_0..15)`, and `DISPATCH_DIRECT`. Rejects Type-0/1/2 packets, predicate bits, truncated packets, all forbidden GFX/PFP/unknown opcodes (`SET_BASE`, `PFP_SYNC_ME`, `SET_CONTEXT_REG`, `DMA_DATA_FILL_MULTI`, draws, non-tail NOPs), bad DMA selectors/counts/alignments/overlaps, malformed descriptors or reserved bits, grid/thread-group mismatches, missing pre/post barriers, and broken mipmap chain continuity.
- **`nvmtl_nblit_verify_mipmap_chain`:** enforces a pure single-chain mipmap IB with exact `passes = array_length * (mip_levels - 1)` dispatches and `0xC381` inter-level barrier pairs.
- **CPU Reference Evaluator (`nvmtl_nblit_ref_*`):** bit-exact offline execution of fills, buffer copies, B2T/T2B/T2T (including RGBA8/BGRA8/sRGB conversion and BC block transfer), IEEE-754 binary16/binary32 float downsampling, and NPOT/sRGB-aware 2x2 box mipmap generation.

## Offline Verification Results

All checks run strictly offline on CPU (`nice -n 15`, `-j2`, zero GPU submits):

- `make check-native-blit-compile`: PASS (`nvmtl_pm4_gfx11_blit.c` + `nvmtl_native_blit.c`, C11 `-Wall -Wextra -Werror`).
- `make test-native-blit` (ASan + UBSan, `-fno-sanitize-recover=all`):
  - `test_native_blit` (P3): **255,137 checks, 0 failures**.
  - `test_native_blit_engine` (P8-2): **11,793 checks, 0 failures**.
- `make check-nmplugin-compile`: PASS (`NVMTLDevice.m` + `nvmtl_vk.c` syntax check).
- `src/nmplugin/build.sh` (staged to temporary `mktemp -d` output, then removed): PASS (bundle links cleanly with `nvmtl_native_blit.o`).
- `python3 -B .github/scripts/privacy_audit.py`: **0 violations**.
