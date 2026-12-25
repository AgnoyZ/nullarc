# Item 275 — SceneKit private fragment-buffer G2 safety audit and fail-closed design (1x)

- **Status:** read-only audit + design proposal (G2-PB1). **No driver source change, no live deployment,
  no live GPU run, and no completion claim for native SceneKit 1x rendering.**
- **Scope:** pure userland scope analysis. This document proposes invariants and a probe plan; it does not
  enable any new path. The default driver behavior is unchanged and remains fail-closed on the SceneKit
  private fragment buffer (`mask=0x10`).
- **Frozen policy (checked by `tests/test_item275_private_buffer_g2_contract.py`):**
  `NVMTL_AIR_COMPILER_GFX_TEX_EXT` stays exact-`"1"` default-OFF; 4x MSAA stays fail-closed
  (`0x400`/`0x800`); `kKextBuild` stays `36`; the Wave32 compute interlock
  (`NVMTL_COMPUTE_WAVE_SIZE=32`, `RADV_PERFTEST` Wave32 token, exact-process `NVMTL_ALLOW_NN`) is untouched;
  the zero-copy and hardware-cursor live configuration (`debug.phxfb_zerocopy`, `debug.phxfb_zc_async`,
  `debug.phxfb_hwcursor`) is untouched.

## 1. Evidence reviewed

- PR #244 (`AgnoyZ/wave18c-scenekit-buffer-bda-fix`, open at base `bea5f92`): commits `6c6db1e`
  (`air.arg_unused` buffer BDAs + shadow-diff coherency isolation) and `c54fe37` (Managed buffer VMID-B
  mirror).
- Wave 18C follow-up 2 live acceptance (2026-12-25): `WAVE18C-FOLLOWUP2-LIVE-ACCEPTANCE.md`;
  `logs/live/A4-M1-scenekit-fc-texext{,-p3}.log`; `A4-M2-scenekit-fc-texext-shadowdiff{,-p3}.log`;
  `logs/live/gates.log`; `logs/diag/scenekit-m1-psfail.log` and `.out`.
- Wave 18C follow-up 1 diagnostic control: `logs/diag/scenekit-p3-nvlog.log` and `.stdout`;
  `logs/live/A4-M1-p3-private-check.log`; `logs/live/gates.log`; `PR-BODY.md`.
- Wave 18C live acceptance (first run): `WAVE18C-LIVE-ACCEPTANCE.md`; `logs/live/A4-M1-scenekit-*.log`;
  `logs/diag/trace-scenekit.log`.

Evidence packs are local shared artifacts and are not part of the repository.

## 2. Observed facts

| Run | Build | Result |
|---|---|---|
| Follow-up 2 M1, no P3 | `c54fe37` | `g2_native_draws=0`, `g2_radv_fallbacks=8`, 4x `refuse mask=0x10 reason=PS buffer binding lacks valid aligned native VMID B backing`, 4x `mask=0x800`; pre/post gate OK (`ws=204`, 8 faults 0, `device_lost=0`, `disk0s1` unmounted). |
| Follow-up 2 M2, no P3 | `c54fe37` | `g2_native_draws=0`, `g2_radv_fallbacks=4`, 4x `refuse mask=0x10 reason=PS buffer binding lacks valid aligned native VMID B backing`; no `g2_coh_desync_rejects`; gate OK. |
| Follow-up 2 M1, `NVMTL_COMPUTE_P3=1` | `c54fe37` | `g2_native_draws=3`, `g2_radv_fallbacks=0`, `g2_submits=1`, `g2_passes_native=1`, `g2_cb_native=1`, `native_transport_failures=1`. Post gate FAILED: WindowServer PID 204 -> 11275, `debug.phx_hang_kills=3`, `debug.phx_device_lost=1`, `disk0s1 Mounted=unknown`; WindowServer crash in `radv_CmdSetBlendConstants` -> `NVMTLDriver -[NVMTLCommandBuffer renderCommandEncoderWithDescriptor:]`; host rebooted 11:48:48. M2 P3 not run (pre-gate fail). |
| Follow-up 1 P3 diagnostic control | `2AF190CF` (pre-PR #244) | Private 262144 buffer got VMID-B backing (`storage 2 -> native-backed (VMID B zero-copy)`) but Managed buffers had no VMID-B backing, so G2 failed closed at VS (`mask=0x10 reason=VS buffer binding lacks valid aligned native VMID B backing`), `g2_native_draws=0`; gate OK. Proves P3 private-buffer B allocation **alone** did not hang; no native G2 submit happened. |
| Earlier 11:28 WindowServer crash | Wave 18B image loaded at boot | Same `radv_CmdSetBlendConstants` stack, WindowServer still on the Wave 18B image; gates after the no-P3 probe had passed. Cause not isolated. |

Frozen counters in this stack: `NVMTL_G2_FB_UNSUPPORTED_STATE` is bit 4 (`0x10`),
`NVMTL_G2_FB_UNSUPPORTED_MSAA` is bit 10 (`0x400`), `NVMTL_G2_FB_UNSUPPORTED_RESOLVE` is bit 11 (`0x800`).

## 3. The exact SceneKit private fragment binding

From the follow-up 2 no-P3 driver diagnostic (`scenekit-m1-psfail.log/.out`) and the PR #244 notes:

- **Storage mode and size:** SceneKit creates `-[NVMTLDevice newBufferWithLength:262144 options:]` with
  storage mode `2` (`MTLStorageModePrivate`, the Metal private storage mode). It is the only
  `newBufferWithLength` log line carrying storage `2` in the run. Without P3, the driver logs
  `newBufferWithLength:262144 storage 2 -> ... VRAM`: `b->_b.map == NULL`, `b->_nativeBuf == NULL`
  (VMID-A VRAM only, no VMID-B backing). The zero-fill census shows a 262144-byte Private buffer cleared by
  the GPU prologue.
- **Binding class:** it is bound as a **fragment (PS) buffer** of the 128x128 1x SceneKit `commonprofile`
  pass. G2 fails closed in the PS validation loop of `nvmtl_native_render_g2_runtime.c`
  (`PS buffer binding lacks valid aligned native VMID B backing`). After PR #244, the Managed
  (`262144 / 39200 / 13824 / 37632 / 8712`) and Shared (`256`) buffers are all native-backed; this Private
  buffer is the **only** buffer that still lacks VMID-B backing, so it is the binding that blocks the 1x
  pass.
- **Shader ABI context:** `commonprofile_frag` declares six dense buffer slots:
  `buffer(0)=scn_commonprofile` (256 B), `buffer(1)=scn_frame` (704 B), `buffer(2)=scn_node` (64 B),
  `buffer(3)=scn_lights` (256 B), `buffer(4)=u_shadowKernel`, `buffer(5)=u_lightIndicesBuffer`.
  PR #244's captured-AIR check reports PS `buffer_unused_mask=0x36` (bits 1, 2, 4, 5 unused; live slots 0
  and 3) and VS `buffer_unused_mask=0x4` (live VS slots 0 and 1); SceneKit binds only the live slots.
  Therefore the Private buffer is bound to one of the two **live PS slots (0 or 3)**.
- **Not recorded in the retained logs:** the exact PS slot index, the exact binding offset, and the byte
  range SceneKit reads. The `0x10` VMID-B refusal diagnostic does not print them on this build. The
  allocated structs are at most 256 B while the buffer is 256 KiB, so a nonzero binding offset is plausible
  (262144 = 1024 x 256 B); this is a hypothesis, not a measurement. The first offline capture step below
  must log `stage/slot/metal_index/offset/size/storage` before any live attempt.

Without P3 the path is safe and fail-closed: every 1x draw is refused with zero native draws, the RADV
fallback produces the snapshot (and 4x MSAA is refused with `0x800` / `0x400`). The blocker is functional,
not a safety failure.

## 4. Why `NVMTL_COMPUTE_P3=1` produced a GPU hang, device lost, WindowServer crash and reboot

### 4.1 Observed causal chain

1. Adding `NVMTL_COMPUTE_BACKEND=native NVMTL_COMPUTE_P3=1` to the M1 command made the driver take the
   compute-P3 private-buffer path in `-[NVMTLDevice newBufferWithLength:options:]` and
   `nvmtl_vk_native_buf_create_private()`. The 262144-byte Private buffer received a VMID-B BO; G2
   validation then accepted the PS binding.
2. G2 encoded and submitted the first native SceneKit pass: `g2_submits=1`, `g2_passes_native=1`,
   `g2_native_draws=3`.
3. That native submission did not retire. The async runtime's native timeout is 2 s
   (`nvmtl_native_async.c`, `rt->timeout_ns`), and a non-retiring/waited submission maps to
   `NVMTL_PM4_ERR_TRANSPORT`, which is counted as `native_transport_failures=1` in
   `nvmtlFinishNativeStatus:`.
4. The kernel recorded three hang kills and one device loss (`debug.phx_hang_kills=3`,
   `debug.phx_device_lost=1`), so this was a real GPU fault/hang, not only an API timeout.
5. The WindowServer crashed in `radv_CmdSetBlendConstants` inside the loaded follow-up 2 driver image
   while recording a command buffer; repeated aborts followed and the host rebooted at 11:48:48.
6. The probe nevertheless printed `snapshot_1x_ok=4 snapshot_4x_ok=4 rc=0`; that probe only checks that a
   non-empty `NSImage`/TIFF was returned, not pixel correctness or completion of the native pass. It is
   not evidence of native rendering. Telemetry also shows `g2_attempts=1`, `g2_cb_total=1` and
   `bus_takeover_commits=1` (vs 16 in the no-P3 run) despite 8 snapshots, so the process did not perform
   the normal per-snapshot GPU work after the first native submit.

### 4.2 What P3 actually does to a Private buffer (code audit)

`NVMTL_COMPUTE_P3=1` is a compute gate, not a G2 render contract. Its conditions are
`NVMTL_COMPUTE_BACKEND=native`, exact `NVMTL_COMPUTE_P3=1`, `NVMTL_COMPUTE_WAVE_SIZE=32` and the exclusions
in `nvmtl_native_compute_p3.c`. When it is on:

- `NVMTLDevice.m` computes `p3_priv_optin` for **every** plain Private buffer of 0 < size <= 64 MiB.
  `hv` becomes 1, and the RADV VkBuffer is created with `host_visible=1` instead of device-local VRAM.
  The follow-up 1 P3 log confirms the change: the storage-2 line has no `VRAM` suffix.
- The zero-fill path in `nvmtl_zero_new_buffer()` sees `b->_b.map` and clears the Private buffer with a
  **CPU memset** instead of the GPU prologue (follow-up 1 P3 log: `CPU-mapped buffers (262144 bytes) cleared
  by memset`).
- `nvmtl_vk_native_buf_create_private(NULL, b->_b.map, len)` allocates a separate VMID-B BO through
  `native_buf_create_impl()` (`nvmtl_phxn_c_bo_alloc`, 4096-byte alignment, low window, domain 0), copies A
  (host-visible RADV memory) into B with `memcpy`, sets `radv_map = b->_b.map`, and marks the coherency
  state `BOTH_CLEAN`.
- Because P3 requires `NVMTL_COMPUTE_BACKEND=native`, the run also enables the process-wide native
  compute configuration and disables RADV bindless-all for translated SPIR-V (`NVMTL_NO_BINDLESS_ALL=1`,
  Set-0 spvcache tag `-nb`). In the M1 probe `air_nir_compute_hits=0`, so no compute dispatch ran, but the
  process configuration and the private-buffer allocation policy changed globally.

This is a semantic change to `MTLStorageModePrivate` buffers (host-visible system-RAM RADV backing, CPU
zero-fill, CPU-readable mapping) made for compute P3, with no G2-specific admission or validation.

### 4.3 Confirmed G2/private design defects in the current code (static audit)

These are defects of the current design regardless of which one triggered the hang:

1. **No capability tag on VMID-B backing.** G2 validation accepts any slot with `fb->native_buf != NULL`.
   A backing created for compute P3 is indistinguishable from one proven safe for G2 render. There is no
   way for G2 to refuse a P3-only backing; setting the compute switch silently changes G2 eligibility.
2. **Weak binding validation.** G2 checks only `native_buf`, `va_b % 4 == 0`, `size != 0` and
   `offset < size` (`nvmtl_native_render_g2_runtime.c` PS/VS loops). It does not check:
   - the AIR/translator alignment promise (the RADV path's align guard logs a promised **16-byte**
     alignment for these bindings; G2 has no align guard);
   - `offset` alignment or `offset + access_span <= size` (the offset is added to the BO base blindly);
   - overflow or that the binding range stays inside one allocated VMID-B BO/window;
   - the exact slot/offset in the VMID-B refusal diagnostic.
3. **No G2-private coherency contract.** The P3 path relies on the generic Shared-buffer state machine.
   A Private buffer is marked `BOTH_CLEAN` after the seed copy, but every later RADV writer of A (GPU
   zero-fill, blit copies, render passes, pre-submit prologues) must be registered as a RADV boundary for
   the A->B copy to happen. `nvmtl_native_radv_before/after()` only iterate the submission's
   `part->resources`; nothing in G2 proves that every A writer is tracked. An untracked writer leaves B
   stale; a missing host map latches `desync`, but there is no explicit fail-closed state for "A was
   written and the boundary was not proven".
4. **Compute-oriented allocation parameters.** `nvmtl_native_buf_create_private()` uses the shared compute
   allocator (4 KiB alignment, low window) and no G2 render-specific alignment, arena-membership or cache
   contract. G2 surface planes use the stricter `nvmtl_vk_native_buf_create_g2_surface()` path; buffer
   mirrors do not have an equivalently strict G2 admission path.
5. **Binding-time copies without ordering (introduced by PR #244's Managed mirror).**
   `nvmtl_g2_sync_managed_native_buf()` copies the Managed shadow into the VMID-B BO on every bind with no
   wait for in-flight native references (it only calls `nvmtl_vk_native_buf_touch`). SceneKit reuses
   buffers across frames; a multi-frame native run can overwrite B while a previous native submission is
   still reading it. (This cannot explain the first-submit hang, but it must be fixed before any
   multi-frame enablement.)
6. **Private-buffer API semantics violated under P3.** With `_nativeBuf` on a Private buffer,
   `-[MTLBuffer contents]` returns the VMID-B host mapping and marks B authoritative (see
   `NVMTLObjects.m` `contents`). Metal Private buffers have no CPU-accessible contents; exposing one
   creates a path for the framework to CPU-write a buffer it believes is GPU-only, bypassing the intended
   coherency protocol. The mirror must stay internal.
7. **Untracked lifetime of the RADV alias.** `nvmtl_native_buf` stores `radv_map` (the RADV host map or
   Managed shadow). `-[NVMTLBuffer dealloc]` retires/park the `nvk_buffer` immediately while the
   `nvmtl_native_buf` can outlive it through deferred references; a later coherency copy could touch a
   retired/reused map.
8. **Bound-but-unused slots are still validated and acquired.** PR #244 validates and acquires any bound
   slot, even when the AIR `air.arg_unused` mask says the shader never reads it. A Private buffer bound to
   an unused slot would therefore still be dragged into G2. Unused slots should never require native
   backing.

### 4.4 What likely hung the GPU (open; to be isolated)

The retained P3 run has **no driver diagnostic log and no GPU hang dump**; only the probe summary and gate
counters remain. The follow-up 1 P3 control had a driver log but never submitted native G2 work. Therefore
the exact faulting instruction is not proven. Candidate mechanisms, all consistent with the evidence:

- **Invalid/unbounded PS BDA or offset.** The SceneKit private binding offset and alignment were never
  checked; a 4-byte-aligned but not 16-byte-aligned VA, or an offset whose access crosses the BO end,
  passes static validation and can fault/hang the shader fetch.
- **Incorrectly synchronized private data.** If the producer of the Private buffer was not registered as
  a RADV boundary, B held stale bytes for data the PS uses (e.g., light/frame data with counts or
  indices); an unbounded loop or out-of-range fetch can hang a shader even without a host crash.
- **New VMID-B inputs admitted together.** PR #244's Managed VBO/IBO mirrors and the P3 private buffer
  both became G2-admissible in the same run, and this was the first native G2 submission of the SceneKit
  `commonprofile` pass shape (3 draws, depth, textures). The hang cannot be attributed to the private
  buffer alone; the Managed mirrors or a pre-existing G2 bug on this pass shape cannot be excluded.
- **WindowServer crash / reboot:** the 11:48 WindowServer stack is consistent with the shared GPU
  device-loss cascade (kernel hang kills and device loss are gate-proven for the P3 run). However the same
  stack occurred at 11:28 on the Wave 18B image after a no-P3 run whose gate had passed, so the stack is
  not uniquely specific to the P3 native IB; that earlier event remains un-isolated.

**Conclusion:** `NVMTL_COMPUTE_P3=1` must never be used as the G2 private-buffer switch. The path is
unsafe and rejected; P3 is a compute opt-in, and the first P3-enabled SceneKit native submit did not
retire and coincided with a GPU hang, device loss, WindowServer crash and host reboot. The current
default-off fail-closed behavior must stay until the design below is implemented and validated.

## 5. Fail-closed design proposal — G2-PB1 (G2 private fragment-buffer support)

G2-PB1 separates a dedicated G2-private admission/coherency path from compute P3. It is **not
implemented** here.

### 5.1 Gate

- Default behavior stays exactly as today: no new gate means `mask=0x10` refusal for a Private PS/VS
  buffer, zero native submits, RADV fallback.
- Proposed gate: `NVMTL_RENDER_G2_PRIVATE_BUF` exact `"1"`, default unset/off, in addition to the
  existing G2 gate (`NVMTL_RENDER_BACKEND=native`, exact process allowlist, `NVMTL_RENDER_G2=1`) and the
  global kill switch (`NVMTL_NO_NATIVE_RENDER=1`). It never enables `NVMTL_COMPUTE_P3`, compute native
  dispatch, or compute private textures.
- `NVMTL_COMPUTE_P3=1` / `NVMTL_COMPUTE_BACKEND=native` must not by themselves make any buffer
  G2-admissible. Enabling either never grants the G2 capability tag of section 5.2.
- The gate is process-scoped and exact-token parsed (no `true`/`1x`/whitespace variants).
- Land order: offline contract tests -> capture-only diagnostic -> synthetic probe -> SceneKit probe,
  each gated by owner approval for live steps.

### 5.2 Admission record and capability tag

Every VMID-B backing carries immutable metadata, and every G2 buffer binding is captured as an explicit
record:

```
backing:  {kind, storage_class, size, base_va, window, align, alias_kind, caps, coh}
capture:  {stage, slot, metal_index, declared, unused, offset, size, storage,
           base_va, va_b, va_a, native_buf, caps, coh_state}
```

- `caps` includes `NVMTL_NB_CAP_G2_BUF` only when the backing was allocated by the G2-private admission
  path for a G2 render binding. Compute P3 backings do not carry it. G2 requires the capability; a pointer
  alone is not enough.
- `alias_kind` is one of `ALIAS_HOST`, `ALIAS_SHADOW`, `ALIAS_TRUE`, `ALIAS_NONE` (section 5.5).
- `unused` comes from the AIR `buffer_unused_mask`; unused declared slots never require a live binding,
  never require a native backing, and never enter the native-buffer acquire list even if SceneKit binds
  something there. They receive a valid aligned placeholder BDA from a bound live slot (never zero).

### 5.3 Invariants

- **I1 Default-off / P3 separation.** With `NVMTL_RENDER_G2_PRIVATE_BUF` unset, G2 refuses Private
  buffer bindings with `mask=0x10` exactly as today. Compute P3 cannot grant G2 admission.
- **I2 Private stays Private to the app.** `contents` returns NULL for a Private buffer; `didModifyRange`
  / `replaceRegion` do not apply; no host pointer is exposed. The A/B aliases are internal driver state.
- **I3 Capability required.** Any G2 buffer slot without `NVMTL_NB_CAP_G2_BUF` on its backing refuses
  before encode.
- **I4 Live-slot-only admission.** Only declared, non-unused, bound PS/VS slots are validated and
  acquired. Bound-but-unused slots are ignored (placeholder BDA).
- **I5 Shape and bounds.** The buffer must be plain (not heap/sub-heap/imported/aliased/no-copy),
  `MTLStorageModePrivate`, `0 < length <= NVMTL_NATIVE_BUF_MAX_BYTES` (64 MiB), with
  `len(_nativeBuf) >= len(_b)` and `len(_b) == declared MTLBuffer length`. Binding requires
  `offset < size`, `size - offset >= declared argument size` (where AIR reflection gives it) and at
  least 16 bytes; additions are overflow-checked in 64-bit.
- **I6 VA and alignment.**
  - B BO base VA is at least 4096-byte aligned and the whole BO lies inside one reported VMID-B window
    (low or high). The allocator records the window; no guessing.
  - `va_b = base_va + offset` must be non-zero and **16-byte aligned** (the AIR graphics ABI promises
    16-byte alignment for buffer arguments and G2 has no align guard). `offset` must be 16-byte aligned.
    Anything weaker fails closed with the exact alignment in the diagnostic.
  - The binding range `[va_b, va_b + (size - offset))` must not intersect any registered VMID-A poison
    range and must stay within the backing BO.
  - If a shader requires a stronger alignment than 16 bytes, that requirement must be recorded in the
    compiled shader metadata and checked; unknown requirements fail closed.
- **I7 Explicit coherency.** Every admitted backing runs the state machine of section 5.4. `BOTH_CLEAN`
  means A and B are known identical. `RADV` means A is authoritative and B must be refreshed before
  native use. `NATIVE` means B is authoritative and A must be refreshed before RADV use. Missing alias
  or an unproven writer latches `DESYNC`; any native commit referencing a `DESYNC` plane refuses
  fail-closed (`mask=0x10`) with zero GPU submission. `DESYNC` is sticky until the buffer is recreated or
  a positively proven full-overwrite recovery completes.
- **I8 Boundary ordering.** No copy or touch of B while a native reference is in flight; no copy or
  touch of A while a RADV reference is in flight; acquire waits for the opposite reference count to reach
  zero. Host copies into a BO are followed by a release/acquire memory barrier before the submission that
  consumes them. Cacheability of the B BO is the same as the already-proven native BO path; if it cannot
  be proven, the path fails closed.
- **I9 Admission before side effects.** All validation and coherency checks run before any BO allocation,
  poison registration, acquire, overwrite recovery or IB encode. A refusal releases every acquired
  reference and leaves the RADV fallback intact.
- **I10 Lifetime.** If the app releases the MTLBuffer while references are outstanding, the VMID-B BO and
  the A-side alias are pinned (or the alias is cleared and the state latched `DESYNC`) until both
  reference counts reach zero. A retired/reused `nvk_buffer` map is never read or written.
- **I11 Diagnostics.** The VMID-B refusal carries:
  `stage=VS|PS slot=<n> metal_index=<n> offset=<n> size=<n> storage=<n> cap=0x<hex> state=<name> why=<reason>`.
  No raw GPU VA is logged (consistent with existing bounded diagnostics); details are bounded per pass.
- **I12 Frozen policy.** 4x MSAA (and any sample count > 1) remains fail-closed `0x400`/`0x800` even
  with G2-PB1 on; `GFX_TEX_EXT` exact-1 default-off; `kKextBuild=36`; Wave32 interlock; zero-copy and
  hardware-cursor live config untouched; pure userland bundle only.

### 5.4 Coherency state machine

States: `INIT`, `BOTH_CLEAN`, `NATIVE`, `RADV`, `DESYNC`, `DEAD`. Reference counters:
`in_flight_native_refs`, `in_flight_radv_refs`.

| Event | Precondition | Action | Next state |
|---|---|---|---|
| create + seed | gate + capability admitted | allocate A and B; zero both; record alias kind | `BOTH_CLEAN` |
| app CPU touch | ever, for Private | refuse (I2) | unchanged |
| `RADV_BEFORE` | `in_flight_native_refs == 0` (else wait/refuse) | if `RADV`/`DESYNC` -> refuse; if `NATIVE` require alias and copy B->A; `radv_refs++` | `BOTH_CLEAN` |
| `RADV_AFTER(ok,wrote)` | RADV ref held | on failure: abort RADV ref; on ok+wrote: state `RADV`; read-only from clean: keep `BOTH_CLEAN`; `radv_refs--` | `RADV` / `BOTH_CLEAN` |
| `NATIVE_ACQUIRE` | `in_flight_radv_refs == 0` (else wait) | if `DESYNC` -> refuse; if `RADV` require alias and copy A->B; `native_refs++` | `NATIVE` |
| `NATIVE_RELEASE(ok,wrote)` | native ref held | `native_refs--`; ok && wrote -> `NATIVE`; failure with clean start and no write -> restore `BOTH_CLEAN`; else unchanged | `NATIVE` / `BOTH_CLEAN` |
| untracked A writer / missing alias at a required copy | any | latch sticky `DESYNC`; refuse future native use | `DESYNC` |
| full-overwrite / full-plane recovery proven | no refs in flight | clear latch only on positive full-coverage proof | `BOTH_CLEAN` |
| `OWNER_RELEASE` | any | if refs zero free both; else pin both / clear alias and mark pending; last release frees | `DEAD` when freed |

The executable model in `tests/test_item275_private_buffer_g2_contract.py` mirrors this table and checks
the fail-closed transitions.

### 5.5 RADV alias behavior

- `ALIAS_NONE`: no A-side mapping. If a boundary requires a copy, latch `DESYNC`; never skip the copy and
  continue. A VRAM-only Private RADV backing has `ALIAS_NONE` in this userland model, so it is refused
  unless a GPU-side copy path or `ALIAS_TRUE` exists.
- `ALIAS_HOST`: host-visible RADV A + separate VMID-B B mirror, whole-buffer CPU copies only between
  boundaries, internal mapping only (never exposed via `contents`). This is the same memory-placement
  change P3 performed, but gated by `NVMTL_RENDER_G2_PRIVATE_BUF`, limited to admitted Private buffers,
  with the full state machine, capability tag and alignment/VA checks. It is **not** zero-copy and must
  be documented as host-memory placement for admitted buffers. This is the only userland-only option
  available today.
- `ALIAS_SHADOW`: the Managed buffer CPU shadow acts as the A-side alias (existing Manager behavior).
  Bind-time refresh must obey I8: no memcpy into B while any native reference is in flight; use the
  state machine/acquire path or a single authoritative shadow. The same rule applies to the existing
  `nvmtl_g2_sync_managed_native_buf()` call sites before multi-frame native use.
- `ALIAS_TRUE`: the same physical pages are reachable by VMID-A (RADV) and VMID-B. This removes copies
  and `DESYNC` on shared writes and is the preferred end state, but it requires Phx/kernel/RADV import
  work (external memory import or a Phx-VMID-A mapping), out of the userland-only scope and subject to
  owner approval. It is recorded as the target design, not implemented.

### 5.6 Prerequisites and non-goals

- Do not use `NVMTL_COMPUTE_P3` as a render switch; do not broaden P3.
- Do not relax 4x MSAA, `GFX_TEX_EXT`, kKextBuild, Wave32, or live zero-copy/hardware-cursor settings.
- Do not merge PR #244 as "SceneKit native is fixed": PR #244 remains a separate fail-closed diagnostic
  improvement; its Managed mirror bind-time copy hazard (5.4/5.5) is a prerequisite to fix before
  multi-frame G2-native use.
- No claim is made that the GPU hang root cause is fully known; the isolated probe plan below is required
  to separate the candidates.

## 6. Isolated probe plan (owner-gated; NOT executed in this audit)

**Never run `NVMTL_COMPUTE_P3=1`.** Keep the existing Wave32 interlock environment. No live EFI, NVRAM,
kext, AuxKC, driver swap, or reboot for any step below; any live step is owner-approved and uses the
existing rollback pack.

### Phase 0 — offline (no GPU)

1. Run the offline contract/model tests and relevant Wave 18C suites.
2. Add a **capture-only** diagnostic path (no submit) that logs the exact `stage/slot/metal_index/offset/
   size/storage` for every PS/VS binding of the SceneKit pass, and run it only through an offline
   encoding harness; verify the exact slot/offset hypothesis before touching hardware.
3. Software-model tests: state machine transitions, admission rejects (misaligned VA/offset, size, cap,
   P3-only backing, unused slots), IB invariant/poison tests.

### Phase 1 — synthetic G2 probe (owner-approved; no SceneKit)

Use the existing G2 synthetic probe harness with one triangle, 128x128 RGBA8 linear RT, D32F depth, one
frame, one submit, readback and pixel compare. Each run is a fresh process, one variable, capture full
driver log under `NVMTL_RENDER_G2_LOG=1`, no `NVMTL_COMPUTE_P3`, no compute backend change:

- **1A control:** PS reads a Shared/setBytes buffer (known-good control). Expect native draw, exact
  pixels, `native_transport_failures=0`.
- **1B private offset 0:** PS reads a `MTLStorageModePrivate` 256 KiB buffer at offset 0 (new gate,
  `ALIAS_HOST`), single draw, single submit, readback compare. Expect native draw, exact pixels, no
  fault.
- **1C offsets:** repeat 1B at offsets 16, 256, 4096 and the last valid 16-aligned offset; misaligned
  offsets 4 and 8 must refuse `mask=0x10` with zero submissions.
- **1D Managed only:** synthetic G2 pass with a Managed VBO/IBO, no Private buffer, to separate PR #244's
  Managed mirror path.
- **1E combined:** Managed VBO/IBO + Private PS buffer, one draw.

Before and after every run use the existing read-only gate (WindowServer PID, all fault counters, device
lost, disk0s1 unmounted, zero-copy/hwcursor sysctls only read). Stop immediately on any non-zero fault
counter, WindowServer PID change, `native_transport_failures`, or device loss; do not retry; preserve the
rollback pack; do not reboot without the owner.

### Phase 2 — SceneKit (only if 1A–1E pass)

1. One `SCNAntialiasingModeNone` snapshot (`--frames 1`), shadow-diff OFF, full driver log; verify native
   draws and **pixel content** (not just non-empty image) against the RADV control.
2. Then `--frames 4` without shadow-diff; verify no fault counters and no transport failures.
3. Then M2 shadow-diff ON (PR #244 behavior) only after the previous two pass.
4. 4x MSAA must continue to refuse with `0x400`/`0x800` in every run.
5. Any gate failure: reject the path, keep the new gate default-off, and make no SceneKit native claim.

Acceptance for a future implementation: `g2_native_draws >= 1`, `g2_radv_fallbacks = 0` for the 1x
pass, `native_transport_failures = 0`, pixel match within tolerance, all gates OK and unchanged
WindowServer PID, no reboot, 4x MSAA still fail-closed.

## 7. Open items / owner decisions

- Choose the alias model: `ALIAS_HOST` (userland only, accepted memory-placement change for admitted
  Private buffers) or wait for `ALIAS_TRUE` (kernel/Phx/RADV import work, owner-approved).
- Approve any live probe window and the exact process allowlist; approve the new gate name/scope.
- Capture the exact SceneKit PS slot/offset before a live attempt.
- Decide whether `NVMTL_COMPUTE_P3` should be made unable to create G2-admissible backings (recommended:
  yes, via the capability tag).
- Separate investigation of the 11:28 WindowServer crash on the Wave 18B image (not isolated).
- PR #244 fixes for the Managed bind-time copy ordering and private `contents` leak are prerequisites.

## 8. References

- `docs/wave18c-scenekit-followup.md` (PR #244).
- `docs/NATIVE-RENDER-G2-METAL-OPTIN.md`, `docs/NATIVE-COMPUTE-P3.md`,
  `docs/STAGE3-AIR-NIR-GRAPHICS-ABI-V2.md`.
- `src/nmplugin/nvmtl_native_render_g2_runtime.c` (PS/VS validation),
  `src/nmplugin/nvmtl_native_render_g2_runtime.h` (refusal masks),
  `src/nmplugin/nvmtl_native_buf_coh.h` (coherency), `src/nmplugin/NVMTLDevice.m` (buffer creation),
  `src/nmplugin/nvmtl_vk.c` (G2 commit, native buf create), `src/nmplugin/nvmtl_native_async.c`
  (timeout/transport), `src/nmplugin/NVMTLEventSync.m` (RADV boundaries).
- `tests/test_item275_private_buffer_g2_contract.py` (offline contract + executable model).
