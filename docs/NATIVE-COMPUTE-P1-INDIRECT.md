# Native Compute P1 — GFX11 MEC indirect compute dispatch (`PKT3_DISPATCH_INDIRECT`)

Status: **live-accepted on the Radeon 780M (2026-12-18).** Native Compute submits to `NVMTL_PM4_IP_COMPUTE`, the
GFX11 **MEC** compute queue, not the GFX/PFP front end. The first P1 encoding emitted `PKT3_SET_BASE` + the
2-payload `PKT3_DISPATCH_INDIRECT`; on live hardware MEC does not accept `PKT3_SET_BASE`, the CP hung, and the
host panicked on a WindowServer watchdog timeout. P1 now emits the 4-dword MEC `PKT3_DISPATCH_INDIRECT` with a
full 64-bit effective VA and no `SET_BASE`; all four live 780M runs passed with the indirect-dispatch CB
4096/4096 bit-exactly (`dispatches_native_indirect=1`, 0 faults, WindowServer PID unchanged). Live acceptance is
recorded in `docs/STAGE3-PHASE6-P1-LIVE-ACCEPTANCE.md`.

`kKextBuild` stays **36** (zero kernel changes). `NVMTL_COMPUTE_BACKEND` unset/`radv` is behaviourally unchanged.

This document covers the P1 deliverable: encoding an indirect compute dispatch into the GFX11 compute PM4 stream,
wiring Metal's `dispatchThreadgroupsWithIndirectBuffer:indirectBufferOffset:threadsPerThreadgroup:` into the
opt-in native backend, the fail-closed invariants that keep an invalid indirect descriptor on RADV, the
`dispatches_native_indirect` telemetry counter, and the offline evidence.

## 1. GFX11 MEC PM4 packet format

Constants and the encoder live in `src/nmplugin/nvmtl_pm4_compute.h/.c`. Every word is derived from the Mesa tree
this project builds against and from the repo's own hardware-validated preamble / `sid.h`:

- `sid.h:44` — `#define PKT3_DISPATCH_INDIRECT 0x16`
- `radv_cmd_buffer.c:15153-15188` (`radv_emit_dispatch_packets`, GFX11 MEC compute path) — emits
  `PKT3(PKT3_DISPATCH_INDIRECT, 2, 0) | PKT3_SHADER_TYPE_S(1)` (3 payload dwords) followed by the 64-bit
  effective args VA (lo, hi) and `dispatch_initiator`. MEC has no `PKT3_SET_BASE` (`0x11`) step.
- RADV ORs `S_00B800_FORCE_START_AT_000(1)` for an indirect dispatch (no `COMPUTE_START_X/Y/Z` is programmed) and
  `S_00B800_CS_W32_EN(1)` for a wave32 shader (`radv_cmd_buffer.c:15133`, `15105`).

The earlier non-MEC form (2 payload dwords: `data_offset` + initiator, reading the args through a `BASE_INDEX 1`
base installed by `SET_BASE`) is rejected: `SET_BASE` is not valid on the MEC compute ring and wedged the CP on
live hardware.

### 1.1 Packet bytes

```
DISPATCH_INDIRECT (opcode 0x16)
  dword 0  header        NVMTL_PKT3_HEADER(0x16, 3) | PKT3_SHADER_TYPE_S(1)   = 0xC0021602
  dword 1  effective_va  (uint32_t)(effective_va & 0xFFFFFFFF)   where effective_va = indirect_va + indirect_offset
  dword 2  effective_va  (uint32_t)(effective_va >> 32)
  dword 3  initiator     COMPUTE_SHADER_EN | FORCE_START_AT_000 | CS_W32_EN = 0x00008005
```

`NVMTL_PKT3_SHADER_TYPE_BIT` (`PKT3_SHADER_TYPE_S(1)`, bit 1) marks the compute queue, matching the proven
preamble's `0xC0017602` / `0xC0037602` `SET_SH_REG` packets.

### 1.2 Argument layout and alignment

`MTLDispatchThreadgroupsIndirectArguments` is three `uint32_t` words (`threadgroupsPerGrid[3]`, 12 bytes =
`NVMTL_PM4_INDIRECT_ARGS_BYTES`). The encoder emits the 4-dword MEC `DISPATCH_INDIRECT` in place of the 5-dword
`DISPATCH_DIRECT`, so `nvmtl_pm4_stage1c_dwords()` / `nvmtl_pm4_batch_dispatch_dwords()` report one fewer dword
for an indirect dispatch. The 36-dword proven preamble, the state/USER_DATA packet shape and the `0xffff1000`
tail are unchanged, so a direct dispatch remains byte-identical.

Both `indirect_va` and `indirect_offset` are 4-byte aligned (enforced by `nvmtl_pm4_validate_indirect`), so the
effective VA is 4-byte aligned and no low-bit fold is needed. The 64-bit sum is checked for wrap before
encoding.

### 1.3 Encoder interface

`nvmtl_pm4_stage1c_dispatch` gains four fields, all zero on the direct path:

| field | meaning |
| --- | --- |
| `int indirect` | non-zero selects MEC `DISPATCH_INDIRECT`; `grid[]` is ignored |
| `uint64_t indirect_va` | indirect args buffer VMID B GPU VA (base) |
| `uint64_t indirect_buffer_size` | buffer length in bytes |
| `uint32_t indirect_offset` | byte offset of the 12-byte args inside the buffer |

The same fields flow through the Stage 1C emitter, the Stage 2 batch engine, the Set-0 descriptor dispatch path
and the async/runtime records, so all native encoders share one implementation and one CP packet-walk gate.

## 2. Fail-closed invariants

Every layer re-validates; a refusal submits nothing and leaves the caller's RADV recording intact.

### 2.1 Encoder (`nvmtl_pm4_validate_indirect`, `nvmtl_pm4_stage1c_validate`, `nvmtl_pm4_validate_ib`)

`nvmtl_pm4_validate_indirect(va, buffer_size, offset, tg_size)` returns `NVMTL_PM4_ERR_INDIRECT` when any of the
following is false:

- `indirect_va != 0` and `(indirect_va & 3) == 0` (4-byte aligned);
- `(offset & 3) == 0` (4-byte aligned, matching the dword args layout);
- `buffer_size != 0`, `offset <= buffer_size`, and `buffer_size - offset >= 12` (no overflow);
- `effective_va = indirect_va + offset` does not wrap 64 bits;
- `tg_size[0..2]` each non-zero and `<= 1024` (`NVMTL_GFX11_MAX_TG_DIM`), and their product `<= 1024`
  (`NVMTL_GFX11_MAX_TG_INVOCATIONS`).

`nvmtl_pm4_stage1c_validate` also keeps the existing Wave32 / `s_endpgm` / 256-byte ISA alignment checks and
skips the CPU-grid non-zero check for indirect dispatches (the grid is GPU-supplied). `nvmtl_pm4_validate_ib` (the
mandatory CP packet walk run by `nvmtl_pm4_batch_end`) accepts and enforces the new packet constraints:

- `PKT3_SET_BASE` (`0x11`) is refused on MEC streams;
- `DISPATCH_INDIRECT` payload count == 3 and the header is the exact MEC `0xC0021602` form; a 2-payload (legacy
  non-MEC) packet or a header without the shader-type bit is refused;
- the 64-bit effective VA is non-zero and 4-byte aligned;
- the initiator has `COMPUTE_SHADER_EN` and `CS_W32_EN` set;
- the scratch-state contract is validated identically for `DISPATCH_DIRECT` and `DISPATCH_INDIRECT`;
- the stream still must end on the proven two-dword `0xffff1000` terminator.

### 2.2 Driver record and commit (`NVMTLObjects.m`, `nvmtl_vk.c`, `nvmtl_native_driver.h`)

`nvmtlNativeRecordBuffer`-style zero-copy fields already exist per Metal buffer. For
`dispatchThreadgroupsWithIndirectBuffer:indirectBufferOffset:threadsPerThreadgroup:` the encoder checks, before
creating/accepting a native dispatch:

- the pipeline exists, is not SASS-only, passes `nvmtl_vk_tg_reject`, and is a native-eligible Set-0 storage
  pipeline with its declared bindings actually bound;
- the args buffer is an `NVMTLBuffer` with a P0 persistent VMID B zero-copy BO (`_nativeBuf`), non-NULL VMID B
  CPU map, non-zero VMID B VA and handle;
- `indirectBufferOffset` is 4-byte aligned, fits `uint32_t`, and `offset + 12 <= buffer length` without
  overflow;
- `g_lim`-reported and GFX11 threadgroup limits hold (`nvmtl_pm4_validate_indirect`).

The translated `metal2vulkan` 12-word push-constant grid block has grid-derived members `threads[0..2]`
(bits 0..2) and `groups[9..11]` (bits 9..11) that the driver cannot compute for a GPU-supplied grid. A pipeline
whose `native_pc_mask` uses any of those bits is refused for an indirect dispatch
(`NVMTL_DRV_NATIVE_PC_INDIRECT_MASK = 0x1F8` allows only the zero `thread_base[3..5]` / `group_base[6..8]`
members); this keeps a shader that reads `threads_per_grid` / `threadgroups_per_grid` on RADV rather than
running with zero grid words.

Commit adds the indirect args buffer as one more zero-copy async binding (deduplicated with any bound shader
buffer naming the same VA/handle/size), registers its RADV address (`vmid_a`) as VMID A poison, and
acquires/releases the persistent BO through the P0 coherence reference counting so `-[MTLBuffer contents]`
(VMID B map) writes and prior RADV writes remain coherent. If any descriptor rule fails, the record is latched
ineligible with `NVMTL_NATIVE_FALLBACK_INDIRECT` and the whole command buffer stays on RADV; textures/samplers
keep `NVMTL_NATIVE_FALLBACK_TEXTURE` and non-zero `rec->candidate` is never restored.

**Interaction with Stage 3 Phase 5C AIR execution.** The AIR layout path is direct-grid only: the Phase 5C AIR
plan build rejects any dispatch with a zero CPU grid, and P1 makes that explicit by abandoning the AIR plan when
`rec->disp[i].indirect` is set. The commit therefore falls through to the Native Set-0/BDA path (which now
encodes the MEC `DISPATCH_INDIRECT`) or to RADV, and the AIR loader/ISA/telemetry code paths remain untouched
for direct dispatches.

### 2.3 Runtime and async address gates (`nvmtl_native_runtime.c`, `nvmtl_native_async.c`)

- `nvmtl_native_rt_commit`: an indirect dispatch's `indirect_va` must pass `nvmtl_native_check_address` (inside
  a live VMID B arena entry, not poison), the owning arena BO must cover the 12-byte args region at
  `indirect_offset`, and the whole-IB poison scan plus CP packet walk still run before the single submit.
- `nvmtl_native_async`: prevalidate requires the indirect args binding to have `is_native_backed == 1` and a
  non-zero `native_va` (staged args buffers are refused: an indirect args buffer is never host-staged); the real
  VA/size/offset are validated with the encoder validator; the submit address gate checks VMID B arena
  ownership, poison, and that the args region fits both the binding's logical size and the owning arena entry.
  Any refusal rolls back the slot/bindings and submits nothing.
- `nvmtl_native_submit_batch` reports `indirect_dispatches` in `nvmtl_native_batch_result`.

## 3. Telemetry

- `NVMTLNativeComputeStats` (in `nvmtl_compute_backend.h`; `nvmtl_compute_backend_stats` is now a typedef alias
  of the same struct) gains `uint64_t dispatches_native_indirect`.
- Exported snapshot helpers in `nvmtl_vk.c`: `nvmtl_vk_native_compute_stats(NVMTLNativeComputeStats *)` and the
  existing `nvmtl_vk_compute_backend_counts()` (same layout).
- `nvmtl_native_async_stats.dispatches_indirect` counts async indirect dispatches;
  `nvmtl_native_rt_stats.dispatches_indirect` counts synchronous runtime ones;
  `nvmtl_native_stats.dispatches_native_indirect` and the batch result carry the same telemetry.
- `tools/native_compute_metal_e2e.mm` reads `nvmtl_vk_native_compute_stats` (fallback to
  `nvmtl_vk_compute_backend_counts` on older bundles), prints
  `dispatches_native=%llu dispatches_radv=%llu dispatches_native_indirect=%llu`, expects
  `dispatches_native_indirect >= 1` in the native proof, and its 4c indirect CB is an expected native indirect
  run (bit-exact result still checked; a valid indirect no longer requires the INDIRECT fallback counter).

## 4. Wiring summary

| file | P1 change |
| --- | --- |
| `src/nmplugin/nvmtl_pm4_compute.h/.c` | MEC opcode/header/initiator, `NVMTL_PM4_ERR_INDIRECT`, indirect dispatch fields, `nvmtl_pm4_validate_indirect`, 4-dword MEC `DISPATCH_INDIRECT` emission, CP-walk gate rules (reject `SET_BASE`, accept 3-payload MEC form), dword sizing |
| `src/nmplugin/nvmtl_compute_backend.h` | `NVMTLNativeComputeStats` + `dispatches_native_indirect` + note helper; alias kept for existing callers |
| `src/nmplugin/nvmtl_native_compute.h/.c` | `nvmtl_native_stats.dispatches_native_indirect`; batch result `indirect_dispatches` |
| `src/nmplugin/nvmtl_native_driver.h` | indirect dispatch record fields, `NVMTL_DRV_NATIVE_PC_INDIRECT_MASK`, `nvmtl_vk_native_rec_record_dispatch_indirect`, `nvmtl_vk_native_compute_stats` |
| `src/nmplugin/nvmtl_vk.c` | indirect record validation, commit binding/coherence/poison wiring, zero grid scalars, stats export/increment |
| `src/nmplugin/nvmtl_native_runtime.h/.c` | indirect address/range gate and `dispatches_indirect` stat |
| `src/nmplugin/nvmtl_native_async.h/.c` | indirect dispatch fields, zero-copy-only prevalidate, address/range gate, encoding, `dispatches_indirect` stat |
| `src/nmplugin/NVMTLObjects.m` | `dispatchThreadgroupsWithIndirectBuffer:` records a valid native indirect dispatch, else latches `NVMTL_NATIVE_FALLBACK_INDIRECT` |
| `tools/native_compute_metal_e2e.mm` | reports `dispatches_native_indirect`, reads the new stats export, P1 indirect CB expectation |
| `tests/test_native_compute_backend.c` | P1 offline tests (see §5) |
| `tests/test_nmplugin_descriptor_mask.py` | re-pinned `BASELINE_SHA256` for the new `nvmtl_vk.c` (refresh patch context unchanged; test passes) |

## 5. Offline validation

All commands were run with `nice -n 15`; CPU only, ASan + UBSan
(`-fsanitize=address,undefined -fno-sanitize-recover=all`), no device, no GPU submit.

| check | result |
| --- | --- |
| `make check-native-compute-compile` | **OK** — 7 TUs (`nvmtl_pm4_compute.c`, `nvmtl_radv_binary.c`, `nvmtl_native_compute.c`, `nvmtl_native_runtime.c`, `nvmtl_native_async.c`, `nvmtl_pm4_phxn_c.c`, `nvmtl_air_nir_loader.c`), `-std=c11 -Wall -Wextra -Werror`, zero warnings |
| `make test-native-compute-backend` | **PASS** — `test_native_compute_backend`: **3718 checks**; `test_native_compute_zerocopy`: **333 checks** |
| `make check-stage3-air-nir-phase5` | **OK** — AIR ABI/loader/PM4 helper/privacy suite (38 tests, 6 Mesa-dependent skipped) |
| `make check-nmplugin-compile` | **OK** — full `NVMTLDevice.m` + `nvmtl_vk.c` umbrella syntax-only (no bundle written) |
| `make native-compute-metal-e2e-build` | **OK** — tool compiles; not run (would submit GPU work) |
| `python3 -B tests/test_nmplugin_descriptor_mask.py` | **PASS** (324 cases × 3 mask modes after re-pin) |

### 5.1 What `tests/test_native_compute_backend.c` proves for P1

- Packet constants: MEC `DISPATCH_INDIRECT` header `0xC0021602`, initiator `0x00008005`, opcode `0x16`,
  4-dword packet size, 12-byte args; `PKT3_SET_BASE` opcode remains identified for rejection.
- Encoder output: exact 4-dword MEC `DISPATCH_INDIRECT` layout (`effective_va_lo`, `effective_va_hi`, initiator)
  with `effective_va = indirect_va + indirect_offset`, no `SET_BASE` header (`0xC0021102`) anywhere, direct
  dispatch absent, preamble and `0xffff1000` tail unchanged, dword count −1 vs `DISPATCH_DIRECT`, non-zero
  offset, 4-mod-8 VA carried verbatim, Set-0 dispatch, single and multiple indirect dispatches in the batch
  engine (including the `same_pipeline` state-skip path).
- Fail-closed refusals: zero VA, unaligned VA/offset, `offset + 12 > size`, empty buffer, 64-bit effective VA
  wrap, zero/over-limit/total-over-1024 threadgroup shape; every refusal leaves the command buffer count
  untouched.
- CP packet-walk gate: `PKT3_SET_BASE` (alone or as the legacy pair), legacy 2-payload `DISPATCH_INDIRECT`
  (`0xC0011602`), wrong payload count (4), missing shader-type bit, zero/unaligned 64-bit VA, missing
  `COMPUTE_SHADER_EN`/`CS_W32_EN` are all rejected with `NVMTL_PM4_ERR_STATE`; two consecutive MEC indirect
  dispatches are accepted.
- Runtime (`nvmtl_native_rt_commit`): valid indirect commit produces a gate-clean IB with exact MEC
  `DISPATCH_INDIRECT` words (`effective_va = args_va + offset`) and `dispatches_indirect == 1`; poisoned VMID A
  indirect VA and an args region past the owning VMID B BO end are refused with
  `NVMTL_NATIVE_FALLBACK_VMID_LEAK` and zero submits; zero/unaligned/OOB descriptors refuse.
- 16-CB async zero-copy indirect pipeline: 16 command buffers in the 16-slot ring, each with native-backed
  zero-copy bindings and a varying `indirectBufferOffset = i*16`, all submit and complete FIFO with
  `staged_copies == 0`, `bytes_staged_in/out == 0`, `dispatches == dispatches_indirect == 16`,
  `zero_copy_bindings == 64`; the last submitted IB bytes are copied out of the host-backed mock, walk cleanly,
  and carry the MEC `effective_va = va + 240`.
- Async fail-closed refusals: staged (non-zero-copy) args buffer, zero native VA, unaligned or out-of-bounds
  offset, out-of-range buffer index, VMID A poison collision (`vmid_refusals >= 1`) and a VA outside the GPUVM
  windows all refuse with zero submits; a following valid descriptor succeeds with `dispatches_indirect == 1`.

## 6. Default `radv` unchanged

`NVMTL_COMPUTE_BACKEND` unset or `radv` makes `nvmtl_vk_native_optin_process()` return 0. No native record is
created, `_nativeBuf` is never allocated, no indirect PM4 is emitted by the native encoder, and the existing RADV
`nvmtl_vk_cmd_dispatch_indirect_tg` path is untouched. All new PM4/validation code is pure C called only on the
opt-in path or by offline tests.

## 7. Remaining work

- Live 780M hardware acceptance of the corrected MEC indirect compute CB is tracked in
  `docs/STAGE3-PHASE6-P1-LIVE-ACCEPTANCE.md`.
