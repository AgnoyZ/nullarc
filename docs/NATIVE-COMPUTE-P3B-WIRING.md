# Native Compute P3B — GFX11 MEC CP-DMA Blit Wiring into `NVMTLBlitCommandEncoder` (Item 119)

**Status:** Offline-verified (`kKextBuild=36`, zero kernel changes, zero live GPU submissions, zero live system edits).  
**Branch:** `AgnoyZ/native-compute-p3b-wiring`

## 1. Architecture Overview

Native Compute P3B wires the standalone GFX11 MEC (`IP_COMPUTE`) CP-DMA blit engine (`src/nmplugin/nvmtl_pm4_gfx11_blit.{h,c}`) into `NVMTLBlitCommandEncoder` and `NVMTLCommandBuffer` (`src/nmplugin/NVMTLObjects.m`) behind an independent opt-in environment gate `NVMTL_BLIT_BACKEND`.

```
MTLBlitCommandEncoder (copyFromBuffer / fillBuffer / copyFromBuffer:toTexture / copyFromTexture:toBuffer / copyFromTexture:toTexture)
  │
  ├── NVMTL_BLIT_BACKEND unset or != "native" (or excluded process)
  │     └── 100% unchanged RADV blit path (zero native allocations, zero runtime open)
  │
  └── NVMTL_BLIT_BACKEND=native (non-excluded process)
        ├── Parallel RADV recording stays intact as the fail-closed fallback
        ├── Pure-C validation + 2D linear sub-rect span planner (nvmtl_pm4_gfx11_blit.c)
        └── At -[NVMTLCommandBuffer commit] (nvmtlTryNativeCommit):
              ├── Any ineligible op / missing VMID B GPUVA / unaligned fill / tiled tex ->
              │     count exact fallback reason & fall back cleanly to RADV
              └── Eligible blit CB ->
                    1. Emit pre-barrier: EVENT_WRITE(CS_PARTIAL_FLUSH) + ACQUIRE_MEM(0xC381)
                    2. Emit CP-DMA PKT3_DMA_DATA chunks (<= 32736 B; RAW_WAIT on subsequent ops)
                    3. Emit post-barrier: ACQUIRE_MEM(0xC381) + 2-dword 0xFFFF1000 tail
                    4. Mandatory CP packet-walk gate + VMID A poison scan (nvmtl_pm4_gfx11_blit_validate_ib)
                    5. Acquire P0 VMID B buffer coherence refs (A->B sync if RADV-dirty)
                    6. Submit onto the shared IP_COMPUTE async ring (nvmtl_native_async_submit_raw_ib)
                    7. On retirement: release P0 refs, signal MTLEvent, invoke Metal completion handlers
```

## 2. Environment Gate (`NVMTL_BLIT_BACKEND`)

| `NVMTL_BLIT_BACKEND` | Process | Behavior |
|---|---|---|
| unset / empty | any | **RADV** (100% unchanged default) |
| `radv` | any | **RADV** (100% unchanged) |
| anything other than exact `native` | any | **RADV** (fail-closed) |
| `native` | `WindowServer`, `loginwindow`, `CoreDisplay`, `Dock`, `WindowManager`, or NULL | **RADV** (hard exclusion, counted as `NVMTL_BLIT_FB_EXCLUDED_PROCESS`) |
| `native` | non-excluded process | Opt-in native MEC CP-DMA blit wiring active |

`NVMTL_BLIT_BACKEND` is independent of `NVMTL_COMPUTE_BACKEND`:
- `NVMTL_BLIT_BACKEND=native` alone enables persistent VMID B P0 BOs for plain `StorageModeShared` buffers and routes eligible blit command buffers natively while compute remains on RADV (with full P0 `before_radv` / `after_radv` coherence).
- `NVMTL_BLIT_BACKEND=native` + `NVMTL_COMPUTE_BACKEND=native` shares the exact same `nvmtl_native_async` 16-slot FIFO `IP_COMPUTE` ring, VMID B context, `MTLEvent`/`MTLSharedEvent` table, and P0 zero-copy BOs.

## 3. Wired Operations & Fail-Closed Preconditions Matrix

| Metal Operation | Native MEC CP-DMA Path | Fail-Closed Fallback Triggers (RADV) |
|---|---|---|
| `copyFromBuffer:sourceOffset:toBuffer:destinationOffset:size:` | Direct L2-coherent `PKT3_DMA_DATA` copy (arbitrary byte alignment, auto-chunked at `32736 B`) | Missing persistent VMID B BO (`MISSING_GPUVA`), shadow/hostPtr buffer, OOB/wrap, overlapping src/dst (`OVERLAP`) |
| `fillBuffer:range:value:` | Direct L2-coherent `PKT3_DMA_DATA` (`SRC_SEL=DATA`, `val * 0x01010101u`, auto-chunked at `32736 B`) | `dst_va % 4 != 0` or `size % 4 != 0` (`UNALIGNED`), missing VMID B BO (`MISSING_GPUVA`), OOB/wrap (`OVERLAP`) |
| `copyFromBuffer:...toTexture:...` | 2D linear buffer-backed texture (`_backBuf != nil`, `!_bufCopy`), `level=0`, `slice=0`; coalesces contiguous spans to 1D copy or emits row-wise CP-DMA | Optimal-tiled / IOSurface / view / alias / `_bufCopy` (`TILED`), `level != 0` or `mips > 1` (`MIP_LEVEL`), `slice != 0` / `arrayLength > 1` / `z != 0` / `depth != 1` (`ARRAY_SLICE`), MSAA (`MULTISAMPLE`), non-2D (`TEXTURE_TYPE`), compressed / depth-stencil / unsupported format / non-zero `MTLBlitOption` (`UNSUPPORTED_FMT`), missing VMID B BO (`MISSING_GPUVA`), overlap/OOB (`OVERLAP`) |
| `copyFromTexture:...toBuffer:...` | Same 2D linear span planner (`tex -> buf`) | Same fail-closed matrix as Buffer -> Texture |
| `copyFromTexture:...toTexture:...` | Same 2D linear span planner (`tex -> tex`), requires exact matching pixel format & bpp | Same fail-closed matrix plus format/bpp mismatch (`UNSUPPORTED_FMT`) and conservative bounding-box overlap check (`OVERLAP`) |
| Other encoders / ops in same CB (`render`, `compute`, `accel`, `generateMipmaps`, `resolveCounters`, `sampleCounters`, `synchronizeResource`) | Not mixed into a standalone blit IB yet | Latches `INELIGIBLE_OP` and executes entire CB on RADV without dropping any pass |

## 4. Cross-Encoder Coherency Contract (Blit ↔ Compute & Blit ↔ RADV)

1. **Intra-CB / Back-to-Back Blit Ops:** Every blit op after op 0 sets `S_506_RAW_WAIT(1)` on its first `PKT3_DMA_DATA` chunk so MEC serializes RAW hazards across chained blits in one IB.
2. **Compute → Blit (same VMID B `IP_COMPUTE` ring):** Every native blit IB begins with `PKT3_EVENT_WRITE(CS_PARTIAL_FLUSH)` (`0xC0004600, 0x00000407`) followed by `PKT3_ACQUIRE_MEM` (`GCR_CNTL = 0xC381`, full compute GLI/GLK/GLV/GL1/GL2 WB+INV) to drain prior compute waves into L2 before CP-DMA reads/overwrites.
3. **Blit → Compute (same VMID B `IP_COMPUTE` ring):** Every native blit IB finishes with `PKT3_ACQUIRE_MEM` (`GCR_CNTL = 0xC381`) before the proven 2-dword `0xFFFF1000` NOP tail, flushing L2 and invalidating shader L0/L1 caches so subsequent compute dispatches and host CPU reads observe coherent bytes immediately on fence retirement.
4. **Blit ↔ RADV (VMID B ↔ VMID A):**
   - Native blit commits acquire P0 coherence refs (`nvmtl_vk_native_buf_acquire`) which wait for any in-flight RADV user and copy `A -> B` if RADV wrote last.
   - RADV commits (`NVMTLEventSync.m`) run `nvmtl_native_radv_before` / `nvmtl_native_radv_after` whenever `nvmtl_vk_native_any_optin_process()` is active, draining in-flight native blit/compute refs and copying `B -> A` before RADV and `A -> B` after RADV.
   - All RADV GPUVAs are registered as VMID A poison and scanned across the entire emitted IB before submission (`nvmtl_pm4_gfx11_blit_validate_ib` + `nvmtl_native_ib_scan_poison` + `nvmtl_native_async_submit_raw_ib`).

## 5. Telemetry

Exported from `NVMTLDriver` (`nvmtl_vk_native_blit_stats(NVMTLNativeBlitStats *out)`), zero stdout spam when logging is disabled:
- `blits_native_ok` — total native blit operations submitted
- `blits_native_fallback` — total fallback command buffers/events
- `blits_native_fallback_reasons[NVMTL_BLIT_FB_REASON_COUNT]` — per-reason breakdown (`DISABLED`, `EXCLUDED_PROCESS`, `NOT_INITIALISED`, `MISSING_GPUVA`, `TILED`, `UNSUPPORTED_FMT`, `MULTISAMPLE`, `TEXTURE_TYPE`, `MIP_LEVEL`, `ARRAY_SLICE`, `UNALIGNED`, `OVERLAP`, `INELIGIBLE_OP`, `LIMIT`, `VMID_GATE`)
- Per-operation breakdown: `blits_native_copy_buf`, `blits_native_fill_buf`, `blits_native_buf_to_tex`, `blits_native_tex_to_buf`, `blits_native_tex_to_tex`, `blits_native_cb_submitted`, `blits_native_bytes`.

## 6. Standalone E2E Tool (`tools/native_blit_metal_e2e.m`)

Build only (`make native-blit-metal-e2e-build` -> `build/tools/native_blit_metal_e2e`). Exercises all 5 Metal blit operations, a chained `Blit -> Compute -> Blit` coherency test (`fillBuffer` -> `add_const_u32` -> `copyFromBuffer`), and fail-closed fallback checks (unaligned fill + optimal-tiled 2D texture), with bit-exact byte verification, Wave32 interlock assertion, and `debug.phx*` fault counter checks.

> Do **NOT** execute `build/tools/native_blit_metal_e2e` against the live GPU without explicit owner approval and staged bundle deployment.

## 7. Offline Verification Evidence

All verification ran strictly offline on CPU (`nice -n 15 make -j2`, **0 GPU submissions**, **0 live system mutations**):

| Target / Check | Result | Notes |
|---|---|---|
| `check-native-blit-compile` | **PASS** | `nvmtl_pm4_gfx11_blit.c`, C11 `-Wall -Wextra -Werror`, 0 warnings |
| `test-native-blit` | **PASS** | `154,333` checks, `0` failures (ASan+UBSan; +108 new P3B checks for env gate, stats, fail-closed texture triggers, 2D sub-rect pitch/offset math, contiguous coalescing, multi-op `ACQUIRE_MEM` packet ordering) |
| `test-native-compute-backend` | **PASS** | `4,248` checks (`test_native_compute_backend`) + `333` checks (`test_native_compute_zerocopy`), 0 regressions (includes P2 T#/S# texture tests) |
| `check-native-compute-compile` | **PASS** | 8 C11 translation units (`-Wall -Wextra -Werror`), 0 warnings |
| `check-nmplugin-compile` | **PASS** | `NVMTLDevice.m` + `NVMTLObjects.m` + `NVMTLEventSync.m` + `nvmtl_vk.c`, 0 new warnings (unchanged 402 pre-existing) |
| `src/nmplugin/build.sh` (into `build/`) | **PASS** | Linked `NVMTLDriver.p3b.test` with `nvmtl_pm4_gfx11_blit.o` and verified exported `nvmtl_vk_native_blit_*` symbols |
| `native-blit-metal-e2e-build` | **PASS** | `tools/native_blit_metal_e2e.m` compiled cleanly (`-fobjc-arc -O2 -Wall -Wextra -Werror`, build only) |
| `test-nmplugin-descriptor-mask` | **PASS** | 324 cases across `unset`/`0`/`1`, `legacy_mismatches=0` (re-pinned `nvmtl_vk.c` SHA-256) |
