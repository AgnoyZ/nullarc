# Native Compute P2: GFX11 Threadgroup LDS, Atomics Gate & Batched Indirect Dispatch

**Status:** Offline-verified (CPU + ASan/UBSan + synthetic Metal API P2 probe offline modes; **0 live GPU submissions**). Live Radeon 780M hardware execution requires explicit owner approval.

---

## 1. Overview & Safety Gates

Native Compute P2 extends the strictly opt-in P0/P1 GFX11 MEC native compute path (`src/nmplugin/nvmtl_native_compute.*`, `src/nmplugin/nvmtl_native_async.*`) with three capabilities while leaving the default `unset`/`radv` path and Wave32 compute interlock 100% unchanged:

1. **Dynamic Threadgroup LDS (`setThreadgroupMemoryLength:atIndex:`)**:
   - Captures per-index dynamic threadgroup memory bindings (indices `0..31`) on the compute encoder.
   - Packs all active dynamic LDS slots with power-of-two alignment (default 16B) on top of the shader's static LDS size (`static_lds_bytes`).
   - Validates `total_lds_bytes <= 65536` (64 KiB GFX11 hardware limit) and encodes `COMPUTE_PGM_RSRC2.LDS_SIZE` (`S_00B84C_LDS_SIZE`, bits `[22:15]`) in exact **128-dword = 512-byte blocks** (`ceil(bytes / 512)`, max `128` blocks).
   - Forces `COMPUTE_PGM_RSRC2` re-emission whenever consecutive dispatches with the same pipeline ISA differ in dynamic LDS size (`same_pipeline` compares patched `rsrc2`).
   - Fails closed back to RADV (`NVMTL_NATIVE_FALLBACK_LDS_LIMIT` / `NVMTL_PM4_ERR_LDS`) on `> 64 KiB` static+dynamic overflow, negative/corrupt length, out-of-range index `>= 32`, or non-power-of-two alignment.

2. **Buffer & Threadgroup Atomics Gate + Cache Coherency**:
   - Explicitly gates supported u32 atomic operation classes (`NVMTL_NATIVE_ATOMIC_BUF_U32_ADD`, `MIN_MAX`, `BITWISE`, `XCHG_CAS`, `TG_U32`) and fails closed (`NVMTL_NATIVE_P2_REJECT_ATOMIC_OP`) on unsupported atomic operations.
   - Automatically enforces GFX11 inter-dispatch cache coherency between consecutive dispatches sharing atomic buffers by emitting:
     1. `PKT3_EVENT_WRITE(CS_PARTIAL_FLUSH)` (`0xC0004600, 0x0407`) — waits for all prior compute shader waves to retire.
     2. `PKT3_ACQUIRE_MEM` (`0xC0065800`, `GCR_CNTL = 0x0000C381` = `GLI_INV | GLK_INV | GLV_INV | GL1_INV | GL2_INV | GL2_WB`) — writes back and invalidates L1/L2 lines so subsequent atomic/buffer loads never observe stale cache lines.

3. **Batched `PKT3_DISPATCH_INDIRECT` in Async Ring (`nvmtl_native_async.c`)**:
   - Supports multiple consecutive indirect dispatches (and mixed direct + indirect dispatches) inside a single command buffer / IB with a single EOP fence completion and zero per-dispatch CPU stalls.
   - Preserves the proven GFX11 MEC 3-payload 64-bit VA `PKT3_DISPATCH_INDIRECT` encoding (`0xC0021602`, `va_lo`, `va_hi`, initiator `0x00008005`; **never** emits `PKT3_SET_BASE`).
   - Enforces strict 4-byte VA/offset alignment (`offset % 4 == 0`) and bounds (`offset + 12 <= buffer_size`) fail-closed before encoding any PM4 dwords.

### Environment Opt-In & Kill-Switch Matrix

| Variable | Value | Behavior |
|---|---|---|
| `NVMTL_COMPUTE_BACKEND` | unset / `radv` (default) | Native compute & P2 completely **OFF** (100% RADV). |
| `NVMTL_COMPUTE_BACKEND` | `native` | Enables P0/P1 opt-in native compute (non-excluded processes). |
| `NVMTL_COMPUTE_P2` | `1` (with `NVMTL_COMPUTE_BACKEND=native`) | Enables P2 dynamic LDS, atomics coherency gate, and batched indirect telemetry. |
| `NVMTL_NO_NATIVE_COMPUTE` | `1` | Master kill-switch; overrides all opt-in variables and forces RADV. |
| `NVMTL_COMPUTE_WAVE_SIZE` | `32` | Preserved RDNA 3 Wave32 compute interlock (never weakened). |

Excluded system processes (such as `WindowServer`) remain permanently excluded even if all opt-in variables are set.

---

## 2. GFX11 `COMPUTE_PGM_RSRC2.LDS_SIZE` Encoding

On GFX11 (`gfx1103`), `COMPUTE_PGM_RSRC2.LDS_SIZE` (`S_00B84C_LDS_SIZE`, bits `[22:15]`) counts 128-dword (512-byte) blocks:

| Total LDS (static + dynamic) | Encoded `LDS_SIZE` blocks | Status |
|---|---|---|
| `0 B` | `0` | Admitted |
| `1 B` .. `512 B` | `1` | Admitted |
| `513 B` .. `1024 B` | `2` | Admitted |
| `32768 B` (32 KiB) | `64` | Admitted |
| `65536 B` (64 KiB) | `128` | Admitted |
| `> 65536 B` | — | **Rejected fail-closed** (`NVMTL_NATIVE_P2_REJECT_LDS_OVERFLOW` / `NVMTL_PM4_ERR_LDS`) |

The P2 helper `nvmtl_native_p2_lds_blocks_gfx11()` and `nvmtl_native_p2_rsrc2_set_lds()` leave the existing P0/P1 `nvmtl_pm4_build_rsrc()` helper untouched for full backward compatibility.

---

## 3. Telemetry & Capability Flags

- **Capability flags** (`src/nmplugin/nvmtl_native_compute.h`):
  - `NVMTL_NATIVE_P2_CAP_LDS_DYNAMIC` (`1 << 0`)
  - `NVMTL_NATIVE_P2_CAP_ATOMICS_COH` (`1 << 1`)
  - `NVMTL_NATIVE_P2_CAP_INDIRECT_BATCH` (`1 << 2`)
- **Telemetry counters** (tracked on both `nvmtl_native_stats` and `nvmtl_native_async_stats`):
  - `dispatches_p2_lds`: dispatches carrying dynamic/patched threadgroup LDS.
  - `dispatches_p2_atomics`: dispatches admitted through the P2 atomics coherency gate.
  - `dispatches_p2_indirect_batched`: indirect dispatches executed in multi-indirect batches (`>= 2` indirect dispatches in a single CB).
  - `p2_barriers_emitted`: inter-dispatch `CS_PARTIAL_FLUSH + ACQUIRE_MEM (0xC381)` barriers emitted.
  - `p2_rejects[NVMTL_NATIVE_P2_REJECT_REASON_COUNT]`: per-reason fail-closed reject counters (`DISABLED`, `KILL_SWITCH`, `LDS_INDEX`, `LDS_OVERFLOW`, `LDS_ALIGN`, `ATOMIC_OP`, `ATOMIC_UNCOHERENT`, `INDIRECT_ALIGN`, `INDIRECT_BOUNDS`).

---

## 4. Synthetic Metal API P2 Probe (`tools/metal_native_compute_p2_probe.m`)

A freshly authored MIT-licensed Metal API probe covers four P2 compute workloads:

1. **`lds_reduction`**: Threadgroup LDS parallel reduction (`threadgroup float shared[256]` + `setThreadgroupMemoryLength:atIndex:0`).
2. **`atomic_histogram`**: Buffer atomic histogram (`device atomic_uint *bins`, `atomic_fetch_add_explicit`).
3. **`indirect_batch_chain`**: 4 consecutive `dispatchThreadgroupsWithIndirectBuffer:` stages in a single command buffer with inter-stage memory barriers and chained output verification.
4. **`failclosed_lds_64k`**: Oversized dynamic threadgroup LDS (`66048 B > 64 KiB`) boundary check proving clean rejection/fallback with zero crash.

### Offline Verification Commands (Zero GPU Submissions)

```sh
nice -n 15 make -j2 check-native-compute-compile
nice -n 15 make -j2 test-native-compute-backend
nice -n 15 make -j2 test-native-compute-p2
nice -n 15 make -j2 test-metal-native-compute-p2-probe
nice -n 15 make -j2 check-nmplugin-compile
```

### Future Owner-Approved Live Hardware Execution (Do NOT run unapproved)

```sh
# Build probe
xcrun clang -fobjc-arc -O2 -Wall -Wextra -Werror -framework Metal -framework Foundation \
    tools/metal_native_compute_p2_probe.m -o build/tools/metal_native_compute_p2_probe

# RADV control baseline
build/tools/metal_native_compute_p2_probe --live --i-understand-live-gpu

# Native Compute P2 opt-in (requires explicit owner approval)
NVMTL_COMPUTE_BACKEND=native NVMTL_COMPUTE_P2=1 NVMTL_COMPUTE_WAVE_SIZE=32 \
    build/tools/metal_native_compute_p2_probe --live --i-understand-live-gpu
```
