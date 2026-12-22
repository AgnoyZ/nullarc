# Wave 12 W12-NM1 — `VMIDB_SHARED` Bus TAKEOVER GPU Hang Root Cause & Fix (Item 239)

**Status:** Offline root-cause analysis, fix, and CPU regression tests complete. Live Radeon 780M
(`gfx1103`, `kKextBuild=36`) acceptance of Gate 4b/4c remains pending explicit owner authorization.
No `src/phxbringup/` changes, no kext/AuxKC/EFI/NVRAM/system mutations.

## 1. Incident Evidence (Wave 11B Stage S2)

- Source: `ac5682be` (PR #186, W11-NM2 submit-capable `VMIDB_SHARED` transport).
- Gate 4b (`metal_native_bus_takeover_probe --live` with `NVMTL_BACKEND=native NVMTL_NATIVE_BUS_TAKEOVER=1`)
  hung immediately after commit: 0-byte stdout, only startup `phx surf-share` / `phx surf-evidence` stderr.
- `09:46:37` (≈14 s after Gate 4b start) `phx-zerocopy` watchdog logged
  `ERROR: runtime watchdog tripped ( hang=0->6)` — `debug.phx_hang_kills` went 0 → 6.
- WindowServer then crash-looped (`WindowServer-2026-12-22-094653.ips` … `-095244.ips`):
  `NVMTLDriver -[NVMTLCommandBuffer renderCommandEncoderWithDescriptor:]` → `libvulkan_radeon radv_CmdSetBlendConstants`
  and later COREANIMATION `"pipeline: Vulkan is not up in this process"`.
- Two kernel watchdog panics (`Kernel-2026-12-22-095508.panic`, `Kernel-2026-12-22-100517.panic`):
  `userspace watchdog timeout: no successful checkins from WindowServer ... in 120 seconds`.
- Root observation: Gate 4a (default RADV) passed; Gate 4b was the **first** time the unified-bus blit
  IB actually reached the GPU. In Wave 10B the same probe used `RADV_BORROWED`, which refused submit
  (`submits_fail_transport=2`, `bus_takeover_commits=0`), hiding the defect.

## 2. Root Cause — Unverified Compute-Blitz `DISPATCH_DIRECT` Plan Reached the MEC

`nvmtl_native_metal_bus.c` routes every `MTLBlitCommandEncoder` op through `bus_blit_run()`
(`src/nmplugin/nvmtl_native_metal_bus.c:2347`) into `nvmtl_native_blit.c`. Before W12-NM1, only the
exact-pitch contiguous copy took the CP-DMA fast path. The Gate 4b probe uses:

- 16×16 `RGBA8Unorm` buffer-backed textures (`row_bytes = 16 × 4 = 64`) with a 256-byte row pitch
  (`bytesPerRow = PROBE_TEX_ROW = 256`) over 8192-byte buffers, and
- `copyFromBuffer:toTexture:` / `copyFromTexture:toBuffer:` `sourceBytesPerRow/destinationBytesPerRow = 256`,
  plus `copyFromTexture:toTexture:`.

Therefore `fast` was false for B2T and T2B (`src_bytes_per_row (256) != rect_row_bytes (64)` and
`lay.row_pitch (256) != rect_row_bytes (64)`), and `copy_texture_to_texture` had no CP-DMA path at all.
All three ops fell into the “compute-blit descriptor/dispatch path”
(`nvmtl_native_blit.c:1342/1517/1678` at `ac5682be`), which called `write_compute_dispatch_raw()`.

That helper emitted only a 28-dword triplet per op:

| dwords | packet | bytes |
|---|---|---|
| 5 | `SET_SH_REG` NUM_THREAD (`0xC0037602`, reg `0x207`, 8/8/1) | `0xC0037602, 0x207, 8, 8, 1` |
| 18 | `SET_SH_REG` USER_DATA_0..15 (`0xC0107602`, reg `0x240`, 16-dword descriptor) | 16-dword blit descriptor |
| 5 | `DISPATCH_DIRECT` (`0xC0031502`, grid, initiator `0x8045`) | `0xC0031502, gx, gy, 1, 0x8045` |

It **never programmed the compute program state** that the hardware-verified compute path always emits
(`src/nmplugin/nvmtl_pm4_compute.c`, `tools/upstream34_layout/ib_preamble_packets.h`):

- no `ACQUIRE_MEM` (`0xC0065800` … GCR `0xC381`) before/after,
- no `COMPUTE_PGM_LO/HI` (SH regs `0x20C/0x20D`, ISA address `>> 8` / `>> 40`),
- no `COMPUTE_PGM_RSRC1/2/3` (`0x212`, `0x213`, `0x228`), `COMPUTE_RESOURCE_LIMITS` (`0x215`),
  `COMPUTE_TMPRING_SIZE` (`0x218`) / `COMPUTE_DISPATCH_SCRATCH_BASE` (`0x210/0x211`),
- and **no blit compute shader ISA exists anywhere in the driver** for descriptor ops 1..5.

Consequently the MEC executed `DISPATCH_DIRECT` with zero/stale program state (VA 0 ISA fetch / stale
SQ state) → CP/MEC hang. `Scheduler::tick` (`src/phxbringup/core/sched/watchdog.cpp`) counted six
wave kills (`debug.phx_hang_kills` 0→6); stage-2 kill-all also killed WindowServer's RADV/CoreDisplay
work, RADV lost its queue context (`pipeline: Vulkan is not up in this process`), WindowServer crashed
in a loop and the userspace watchdog panicked after 120 s.

### Secondary defects found during the audit

1. **`nvmtl_native_bus_compute_dispatch()` emitted an incomplete compute sequence**
   (`nvmtl_native_metal_bus.c:2256` at `ac5682be`): only `encode_bind_pipeline` scratch config +
   `SET_SH_REG PGM_LO/HI` + `NUM_THREAD` + `DISPATCH_DIRECT` — no `PGM_RSRC1/2/3`,
   `RESOURCE_LIMITS`, or `ACQUIRE_MEM`. It is not wired into the ObjC env, but had the same hang
   signature if ever enabled; now fails closed (`FALLBACK_UNSUPPORTED` / RADV).
2. **No `RAW_WAIT` between chained bus blit ops.** Each `bus_blit_run()` used a fresh local blit ctx,
   so the first `PKT3_DMA_DATA` of ops after the first lacked `S_506_RAW_WAIT` (bit 30). W12-NM1 sets
   `ctx.force_raw_wait_first_dma = prior_packets` so the first chunk of every subsequent op serializes
   against earlier CP-DMA writes (matching `docs/NATIVE-COMPUTE-P3B-WIRING.md`).
3. **Transport / VMID / VA / EOP audit (no defect found):** the `VMIDB_SHARED` transport attaches to
   `g_native_phxn` (same GPUVM page table as `_nativeBuf`), places all bus BOs in the top quarter
   (`≥ 3/4` of `[va_low_first, va_low_last]`), maps them R|W|X, allocates its own two contexts, and
   its `PHXN_SEL_SUBMIT` emits the same compute-queue packets as the live-verified Native Compute P3
   path. The bus EOP fence uses kernel-matching `RELEASE_MEM` (`0xC0064900`, GCR `0x06603514`,
   `DATA_SEL=64` `0x40000000`), identical to `submit.cpp::emitFence`; event signals use the same proven
   `RELEASE_MEM` shape. These are now locked by an end-to-end mock-transport IB contract test.

## 3. Fix

### 3.1 Blit engine: CP-DMA-only default, fail-closed otherwise (`nvmtl_native_blit.[ch]`)

- Added `NVMTL_NBLIT_ERR_UNSUPPORTED_OP` (`nvmtl_native_blit.h` status enum).
- Added `allow_unverified_compute_plan` to `nvmtl_native_blit_ctx` (default `0`, set explicitly in
  `nvmtl_nblit_init`, preserved across `nvmtl_nblit_reset`). The old 16-dword descriptor planner is
  reachable only when an offline test opts in; **no live caller sets it**.
- Added `nblit_emit_row_copy()` (`nvmtl_native_blit.c:978`): emits pre/post
  `EVENT_WRITE(CS_PARTIAL_FLUSH)` (`0xC0004600`, `0x0407`) + `ACQUIRE_MEM` (`0xC0065800`, GCR `0xC381`)
  barrier pairs around chunked `PKT3_DMA_DATA` (`0xC0055000`, word1 `0x60300000` L2→L2, ≤ 32736 B)
  row copies, with full overflow/capacity validation before IB mutation and `RAW_WAIT` on request.
- Default (production) behavior:
  - `b2t` / `t2b`: contiguous fast path unchanged; padded/sub-rect linear uncompressed textures now take
    the row-wise CP-DMA path (`src_base + y*src_pitch` → `dst_base + y*dst_pitch`, 4-byte-aligned row
    geometry required). Tiled/compressed/non-4B-aligned → `NVMTL_NBLIT_ERR_UNSUPPORTED_OP`.
  - `t2t`: identical-format linear uncompressed copies use row-wise CP-DMA; cross-format (e.g.
    BGRA8↔RGBA8), tiled, compressed → `ERR_UNSUPPORTED_OP` (never a raw channel-wrong byte copy).
  - unaligned `fillBuffer` and `generateMipmaps` (no shader ISA) → `ERR_UNSUPPORTED_OP`, IB untouched.
  - aligned fill / buffer copy / sync / optimize keep their proven packet shapes.
- `nvmtl_nblit_verify_ib_safe()` (`nvmtl_native_blit.c:2649`) runs the packet walk and rejects any
  `SET_SH_REG` / `DISPATCH_DIRECT`/compute-plan IB with `ERR_UNSUPPORTED_OP`.

### 3.2 Unified bus safety gates (`nvmtl_native_metal_bus.c`)

- `bus_blit_run()` (`:2380`) hard-sets `ctx.allow_unverified_compute_plan = 0`, sets
  `force_raw_wait_first_dma` when the core cmdbuf already holds packets, and validates every emitted
  op IB with `nvmtl_nblit_verify_ib_safe()` (`:2415`) before appending to the submission IB.
- `bus_blit_map_status()` maps `NVMTL_NBLIT_ERR_UNSUPPORTED_OP` to `FALLBACK_UNSUPPORTED`, so
  unsupported texture/mipmap ops yield `GATE_PASSTHROUGH` and poison TAKEOVER so RADV records the
  untouched op (never drop work, never emit unsafe PM4).
- `nvmtl_native_bus_compute_dispatch()` now fails closed with `FALLBACK_UNSUPPORTED` after validating
  arguments/pipeline handle, emitting zero PM4.

### 3.3 Headless native present gate (W12-NM1 target 2)

- `NVMTLObjects.h`: added `_presentWindowAttached` ivar.
- `NVMTLObjects.m`: added `nvmtl_present_drawable_window_attached()` (`:7795`) — checks
  `CAMetalDrawable.layer` superlayer / delegate `window`, with an on-screen window fallback via
  `CGWindowListCopyWindowInfo` (WindowServer's own drawables are display-attached by construction
  and skip the self-IPC fallback). The flag is captured in
  `nvmtlRecordDrawable:presentation:` (`:7985`, stored `:8130`) and reset at completion (`:9357`).
- Native present completion now calls `nvmtl_present_native_execute_ex(..., window_attached, ...)`
  (`:9323`) instead of `nvmtl_present_native_execute()`. Windowed `CAMetalLayer` still takes the
  proven native present path; headless drawables fail closed to `headless_radv_fallback`
  (`present_headless_rejects` increments, `radv_fallbacks` increments, zero wait/present side effects).

### 3.4 Success-path observability (W12-NM1 target 3)

- `nvmtl_surf_share.c` (`:1427`): the opt-in (`NVMTL_PHX_SS_EVIDENCE=1`) `op=export` success evidence
  line now includes `cookie=%llu live=%u cap=%u` (client live count via
  `nvmtl_surf_share_live_count()`, cap `NVMTL_SS_MAX_SURFACES=64`); the bounded `phx surf-share:
  ... exported` success line (`:1422`) carries `cookie=... live=.../cap` too. Refusal path unchanged.
- `NVMTLObjects.m` (`:9332`): the native present summary line now includes `headless_rejects=%llu`;
  and (`:9344`) a `native present: success descriptor sid=... va=0x... pitch=... len=... cookie=...
  width=... height=... window_attached=...` line is emitted on the first success or whenever
  `NVMTL_RENDER_G2_LOG=1` / `NVMTL_PHX_SS_EVIDENCE=1` is set (no per-frame spam).

## 4. Offline Verification

- `tests/test_wave12_nm1_blit_safety.c` (new, ASan/UBSan): probe-geometry row-wise DMA packet/VA
  contract, RAW_WAIT placement, fail-closed unsupported ops, safe verifier rejecting planner IB.
- `tests/test_native_bus_phx_bridge.c`: new `test_vmidb_shared_probe_blit_contract` captures the
  submitted IB on a fake `PHXN_SEL_SUBMIT` for the exact probe op sequence and asserts:
  - `SET_SH_REG=0`, `DISPATCH_DIRECT=0`, `DMA=50` (fill 1 + copy 1 + 16 rows × 3 texture ops),
    `EVENT_WRITE=10`, `ACQUIRE_MEM=10`, `RAW_WAIT=4`, two `RELEASE_MEM` (event signal + EOP fence)
    with `w1=0x06603514`, `w2=0x40000000`, final fence value = submit sequence;
  - submitted IB VA is inside a READ|WRITE|EXEC `GEMVA`-mapped top-quarter bus BO; IP is COMPUTE;
  - cb2 wait IB contains exactly one `WAIT_REG_MEM64` (`0xC0079300`, control `0x15`, ref 1, mask all
    ones, 8-aligned mapped address) and zero compute-plan packets.
- `tests/test_native_blit_engine.c`: legacy offline deliverable covers the opt-in planner mode
  (`allow_unverified_compute_plan=1`) and passes unchanged.
- `tests/test_wave12_nm1_bus_takeover_hang_fix.py` (new): source/contract checks for all three
  targets + root-cause doc + `kKextBuild=36`.
- Wired into `Makefile` (`test-wave12-nm1`, `NATIVE_METAL_ALL_TARGETS`) and
  `tools/nullarc_offline_ci.py` (`wave12-nm1-bus-takeover-hang-fix` suite).

**Final offline result:** `nice -n 15 python3 tools/nullarc_offline_ci.py --jobs 2` →
`OVERALL: PASS (57 PASS / 0 FAIL / 0 TIMEOUT / 0 SKIPPED / 0 DRY_RUN)`;
`nice -n 15 python3 tests/test_wave10_air_nir_multibuf_fc.py` → 8/8 OK;
privacy audit (strict explicit-file scan) → 0 violations; bundle link check
(`src/nmplugin/build.sh` into a temp dir) succeeded. `src/phxbringup/` is untouched and `kKextBuild=36`.

**Honest scope:** these tests are CPU/dry-run only; they do not authorize a live GPU acceptance claim.
Gate 4b/4c live re-attempt requires owner-approved staging and explicit approval.
