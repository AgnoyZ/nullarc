# Item 275 — SceneKit private fragment-buffer G2 safety audit and fail-closed design (1x)

- **Status:** read-only audit (Item 275) plus **offline implementation of the approved A-authoritative
  A->B Private G2 mirror design (G2-PB1A)**, with the Item 284 Private G2 VA hardening (16-byte
  alignment, canonical/non-overflowing VA and declared-size/bounds checks) and the Item 285 explicit
  `air.arg_unused` graphics buffer-slot liveness contract. The new path is behind the default-OFF exact-`"1"` gate
  `NVMTL_RENDER_G2_PRIVATE_BUF`; no live deployment, no live GPU run, no hardware probe, and **no completion claim for native SceneKit 1x rendering**.
- **Scope:** pure userland offline code/test path. The default driver behavior is unchanged and remains
  fail-closed on the SceneKit private fragment buffer (`mask=0x10`); `NVMTL_COMPUTE_P3` cannot unlock
  G2 Private admission.
- **Frozen policy (checked by `tests/test_item275_private_buffer_g2_contract.py`):**
  `NVMTL_AIR_COMPILER_GFX_TEX_EXT` stays exact-`"1"` default-OFF; 4x MSAA stays fail-closed
  (`0x400`/`0x800`); `kKextBuild` stays `36`; the Wave32 compute interlock
  (`NVMTL_COMPUTE_WAVE_SIZE=32`, `RADV_PERFTEST` Wave32 token, exact-process `NVMTL_ALLOW_NN`) is untouched.
  This offline change adds no live sysctl, kill-switch, driver or GPU-probe writes for the zero-copy and
  hardware-cursor configuration (`debug.phxfb_zerocopy`, `debug.phxfb_zc_async`, `debug.phxfb_hwcursor`);
  current live values are outside this offline task and are **not claimed unchanged**.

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
default-off fail-closed behavior stays until the offline implementation below is validated on hardware
by an owner-approved isolated probe.

## 5. Fail-closed design and offline implementation — G2-PB1A (A-authoritative Private G2 mirror)

G2-PB1 separates a dedicated G2-private admission/coherency path from compute P3. The owner approved
the read-only A -> B mirror design; the **offline code/test path** now implements it:

- `src/nmplugin/nvmtl_g2_private_mirror.h` — pure-C11 policy/state machine (no allocation, I/O, locks,
  GPU or Metal calls; shared inline implementation used by the driver and the ASan/UBSan unit suite).
- `tests/test_g2_private_mirror.c` — focused offline tests for A authority, mirror refresh, the
  fence/visibility contract, every reject path, and refused native writes.
- `src/nmplugin/NVMTLDevice.m`, `nvmtl_native_driver.h`, `nvmtl_vk.c`, `NVMTLObjects.h/.m`,
  `nvmtl_native_render_g2_runtime.c/.h` — default-OFF gated wiring: Private mirror allocation, G2
  VS/PS/vertex-descriptor/IBO validation, commit acquire/refresh/fence, RADV dirty tracking and
  owner-release lifetime handling.
- `tests/test_item275_private_buffer_g2_contract.py` — source/document contract plus the frozen-policy
  checks.

No live GPU, hardware, EFI, NVRAM, kext, AuxKC, driver-swap or reboot work was performed for this
implementation; the isolated probe plan in section 6 is still required before any SceneKit native
acceptance claim.

### 5.1 Gate and independence from compute/P3

- Default behavior is unchanged: with `NVMTL_RENDER_G2_PRIVATE_BUF` unset, a Private PS/VS/IBO binding
  refuses `mask=0x10` with zero native submits and RADV fallback intact.
- Gate: `NVMTL_RENDER_G2_PRIVATE_BUF` **exact `"1"` only** (`nvmtl_g2_pmirror_env_selected()`), default
  OFF, in addition to the existing G2 gate (`NVMTL_RENDER_BACKEND=native`, exact process allowlist,
  `NVMTL_RENDER_G2=1`) and the global kill switch (`NVMTL_NO_NATIVE_RENDER=1`). `0`, `true`, `1 `, `10`
  and other variants stay OFF.
- The gate and creation helper never consult `NVMTL_COMPUTE_P3`, `NVMTL_COMPUTE_BACKEND`,
  `nvmtl_vk_native_p3_optin_process()` or the Wave32 compute interlock. The G2 Private path is
  process-scoped and independent of compute/P3.
- If compute P3 also opts a buffer into its own private path, P3 keeps ownership of that backing; it has
  no G2 private mirror, so G2 refuses the Private binding fail-closed (P3 cannot unlock G2).
- Enabling the G2 private gate never enables compute P3, compute native dispatch, or compute private
  textures.

### 5.2 Admission record / backing distinction

```
backing:  {is_g2_private, alias_kind=ALIAS_HOST, a_host, b_host, b_va, len, b_capacity,
           radv_refs, native_read_refs, refresh_count, fence_count, state, sticky_desync}
capture:  {stage, slot, va_b, va_a, native_buf, size, offset, is_private, private_mirror}
```

- A G2 private backing is identified by the G2-owned `nvmtl_native_buf` mirror (`is_g2_private`; opaque
  mirror pointer returned by `nvmtl_vk_native_buf_g2_private_mirror()`). G2 requires that mirror for
  every `MTLStorageModePrivate` slot; a non-NULL `native_buf` from compute P3 is **not** sufficient.
- `is_private` is recorded on the capture slot by `nvmtl_g2_runtime_capture_mark_private_mirror()` even
  when the mirror is absent, so a compute-P3-only private backing is refused rather than silently
  accepted. Indexed draws carry the same pair on `nvmtl_g2_runtime_draw_desc`
  (`ibo_is_private` / `ibo_private_mirror`).
- `ALIAS_HOST` is the implemented alias: the RADV VMID-A copy is host-visible and authoritative, and a
  separate VMID-B BO is the read-only mirror. `ALIAS_SHADOW`, `ALIAS_TRUE` and `ALIAS_NONE` remain
  design-only (section 5.5); `ALIAS_NONE` is refused at admission.

### 5.3 Invariants (implemented unless marked future)

- **I1 Default-off / P3 separation.** With `NVMTL_RENDER_G2_PRIVATE_BUF` unset, G2 refuses Private
  buffer bindings with `mask=0x10` exactly as today. Compute P3 cannot grant G2 admission.
- **I2 Private stays Private to the app.** `-[NVMTLBuffer contents]` and `nvmtl_buf_cpu()` return NULL
  for a G2 private mirror; `didModifyRange:` is ignored; the B mapping is internal driver state only.
- **I3 Mirror required.** A Private G2 slot without a G2 private mirror (`private_mirror == NULL`) is
  refused (including a compute-P3-only `native_buf`). Non-private Shared buffers keep their existing
  path unchanged.
- **I4 Unused declared slots** (implemented, Item 285; see `docs/item285-g2-unused-buffer-slots.md`):
  explicit AIR/NIR `!"air.arg_unused"` declared buffer slots keep their dense compiled slot but never
  require a Metal binding, never trigger Private mirror validation/refusal/refresh/fence/native-read
  reference acquisition, and never receive a bound invalid VA as a BDA (a safe validated fallback BDA is
  emitted). Commit native-buffer acquisition is filtered by capture-side per-stage liveness so explicit
  unused declared slots and undeclared extra bound slots are not acquired. Live shader-referenced slots
  remain fully validated under the Item 284 16-byte/canonical/bounds contract; missing, malformed or
  ambiguous usage metadata fails closed as live. Vertex-descriptor and index-buffer liveness are
  unchanged. PR #244's Managed mirror remains outside this base.
- **I5 Shape and bounds.** Plain Private buffer (not heap/sub-heap/imported/aliased/no-copy),
  `0 < length <= NVMTL_G2_PMIRROR_MAX_BYTES` (64 MiB), `b_capacity >= len`, `size == len`, `offset <
  size`, `offset` 16-byte aligned, `va_b == b_va + offset`, and `[va_b, va_b + (size - offset))` lies
  inside the B BO. The declared `b_va + offset`, `va_b + (size - offset)` and `b_va + b_capacity`
  arithmetic is checked for 64-bit overflow and canonical-range containment before any side effect.
  Every refusal latches sticky `DESYNC`.
- **I6 VA and alignment.** The base `b_va` and binding `va_b = b_va + offset` must be non-zero,
  **16-byte aligned** and canonical 48-bit GPU VAs; `offset` is 16-byte aligned, so valid offsets are
  `0`, `16`, ... up to the last 16-aligned slice (offset `len - 16`). Offsets `4/8/12` (and any other
  non-16-byte offset) or a misaligned base/binding refuse with `va_align16`; a non-canonical base or
  binding refuses with `va_noncanonical`; overflow or out-of-bounds arithmetic refuses with `bounds`.
  All refusals happen on the Private PS/VS validation path (`g2_rt_private_slice_validate()` in
  `nvmtl_native_render_g2_runtime.c`) and in the mirror policy before any copy, fence, native-read
  reference or submit. The B BO stays inside the reported VMID-B window by allocator construction.
- **I7 A-authoritative coherency.** States are `CLEAN` (A and B identical; A authoritative), `DIRTY`
  (A changed; B stale; one-way refresh required), `DESYNC` (sticky fail-closed) and `EMPTY`.
  `B` is never authoritative and there is no B -> A copy. Every A writer must make the mirror DIRTY;
  an unresolved dirty/coherency state (dirty with in-flight refs, unknown/corrupt state, readiness
  check on DIRTY, fence failure) latches sticky `DESYNC`. Any native commit referencing a `DESYNC`
  mirror refuses with zero GPU submission.
- **I8 Boundary, fence and visibility ordering.** `prepare_native_read()` runs: validate static
  invariants -> if DIRTY and no refs are in flight, copy A -> B -> full host memory fence
  (`__atomic_thread_fence(__ATOMIC_SEQ_CST)`, optional test hook) -> mark CLEAN -> increment
  `native_read_refs`. The native read reference is acquired only **after** the copy and fence succeed;
  a fence failure latches `DESYNC` and never acquires the reference. No refresh while `radv_refs` or
  `native_read_refs` is non-zero; RADV begin waits for native reads to drain; native acquire waits for
  RADV references to drain. `radv_refs` on a CLEAN mirror return transient `BUSY` (no latch), while a
  DIRTY mirror that cannot be resolved latches `DIRTY_STATE`.
- **I9 Admission before side effects.** Static validation and sticky checks run before encode/submit;
  refusal releases references and leaves RADV fallback intact. G2 validation refuses before any
  acquire/encode; the driver's acquire additionally validates before copying.
- **I10 Lifetime.** On owner release the driver clears `a_host` (a retired/reused RADV map can never be
  read by a later refresh) and frees the VMID-B BO only when both `radv_refs` and `native_read_refs`
  are zero; in-flight native reads keep B pinned. `owner_gone` + idle releases are handled on the
  release/after-radv/abort paths.
- **I11 Native writes refused.** `nvmtl_g2_pmirror_native_write()` always refuses and latches sticky
  `DESYNC`, leaving A and B bytes untouched. The driver routes `nvmtl_vk_native_buf_touch`,
  `mark_cpu_upload_ex` and `render_io_fill_native` for a G2 private mirror to that refusal; no native
  pass can write B.
- **I12 Diagnostics.** A private-mirror refusal reports the status name plus `slot`, `offset` and
  `size` (for example `PS private buffer mirror refused: va_align16 (slot=0 offset=4 size=262144)`);
  no raw GPU VA is logged. The existing non-private refusal substrings are preserved.
- **I13 Frozen policy.** 4x MSAA (any sample count > 1) remains fail-closed `0x400`/`0x800` even with
  G2-PB1A on; `NVMTL_AIR_COMPILER_GFX_TEX_EXT` exact-1 default-off; `kKextBuild=36`; Wave32 interlock;
  this offline change performs no live zero-copy/hardware-cursor configuration writes (current live
  values are not claimed unchanged); pure userland bundle only.

### 5.4 Coherency state machine (implemented)

States: `EMPTY`, `CLEAN`, `DIRTY`, `DESYNC`. Reference counters: `radv_refs`, `native_read_refs`.
A is authoritative in every non-EMPTY state; B is read-only for native G2.

| Event | Precondition | Action | Next state |
|---|---|---|---|
| `init(gate, A, B, b_va, len, cap)` | gate exact "1"; host aliases present; 16-byte aligned canonical VA; non-overflowing range; size/capacity OK | zero state; A/B already seeded by creation | `CLEAN` |
| app CPU touch | ever, Private | refuse + latch `DESYNC`; never touch B | `DESYNC` |
| `native_write()` | any | increment refusal; latch `DESYNC`; A/B untouched | `DESYNC` |
| `validate_binding(va_b, size, offset)` | missing alias / bad 16-byte or non-canonical VA / overflow / size / bounds / corrupt state | latch `DESYNC` with the exact status | `DESYNC` |
| `radv_begin()` | no native read in flight else `BUSY` | `radv_refs++`; no B -> A copy; DESYNC stays | unchanged |
| `radv_end(ok, wrote)` | `radv_refs > 0` | ok && wrote -> `DIRTY` (unless sticky); read-only/failed keeps state; `radv_refs--` | `DIRTY` / unchanged |
| `radv_abort()` | `radv_refs > 0` | `radv_refs--`; no dirtying | unchanged |
| `mark_dirty()` | not DESYNC | A-side writer changed A | `DIRTY` |
| `prepare_native_read()` | static valid; `radv_refs == 0` | CLEAN: no copy; DIRTY with zero refs: copy A -> B, fence, then `refresh_count++`, `fence_count++`; DIRTY with refs/native reads: latch `DIRTY_STATE`; `native_read_refs++` only on success | `CLEAN` on success; `DESYNC` on latch |
| `native_read_release()` | `native_read_refs > 0` | `native_read_refs--`; A untouched, B stays read-only | unchanged |
| `check_ready()` | mirror must be statically valid and `CLEAN` | DIRTY latches `DIRTY_STATE` | `DESYNC` on dirty |
| `owner_release` (driver) | refs zero -> free; else pin/clear A alias | no stale A alias refresh; last release frees | freed |

The executable policy is `src/nmplugin/nvmtl_g2_private_mirror.h`; `tests/test_g2_private_mirror.c`
and the Python model in `tests/test_item275_private_buffer_g2_contract.py` both exercise it.

### 5.5 RADV alias behavior

- `ALIAS_NONE`: no A-side mapping. Refused at admission; an unresolved copy latch is impossible
  (`DESYNC`). A VRAM-only Private RADV backing has no host alias and is therefore refused unless a
  GPU-side copy path or `ALIAS_TRUE` exists.
- `ALIAS_HOST` (**implemented offline**): host-visible RADV A + separate VMID-B B mirror; whole-buffer
  CPU copy only A -> B between boundaries; internal mapping only, never exposed through `contents`.
  This is the same memory-placement change P3 performed, but behind the dedicated gate, limited to
  admitted Private buffers, with A-authority/read-only-B semantics, alignment/bounds/fence checks and
  sticky failure. It is **not** zero-copy; the creation log says `G2 private A->B mirror` to avoid
  claiming zero-copy.
- `ALIAS_SHADOW` (design-only): Managed CPU shadow as a separate A-side alias; PR #244's bind-time
  copy still needs the I8 ordering fix before multi-frame native use.
- `ALIAS_TRUE` (design-only, preferred end state): same physical pages reachable by VMID-A (RADV) and
  VMID-B; requires kernel/Phx/RADV import work, out of scope and owner approval required.

### 5.6 What the offline implementation changes in the driver

- `nvmtl_g2_private_mirror.h`: pure policy above (`nvmtl_g2_pmirror_*`).
- `NVMTLDevice.m`: when the G2 gate + G2 opt-in are active and P3 is not taking ownership, a plain
  Private buffer <= 64 MiB is created host-visible (A alias) and `nvmtl_vk_native_buf_create_g2_private()`
  allocates the B BO and initializes the mirror. Private buffers stay unchanged when the gate is off.
- `nvmtl_native_driver.h` / `nvmtl_vk.c`: new exact-one gate, creation/accessor helpers, mirror branch in
  acquire (validate + one-way refresh + fence + native read ref), release, RADV before/after/abort,
  owner release, coherence check, CPU touch/upload refusal, and the `render_io_fill_native` native-write
  refusal. The existing Shared / P3 / G2-surface coherency paths are untouched.
- `NVMTLObjects.h/.m`: Private G2 mirror buffers never expose `contents`/`nvmtl_buf_cpu`, ignore
  `didModifyRange:`, mark the G2 capture slot with `is_private`/mirror, and mark indexed draws with
  `ibo_is_private`/`ibo_private_mirror`.
- `nvmtl_native_render_g2_runtime.c/.h`: capture slot/draw fields, `mark_private_mirror()` API, and
  fail-closed validation for VS, PS, vertex-descriptor buffers and IBO. A private slot without a G2
  mirror is refused (so a P3-only backing cannot pass). Item 284 adds the 16-byte base/bound VA
  alignment, canonical-VA, non-overflowing and declared-size/bounds checks on the Private PS/VS
  validation path; a private mirror refusal carries the exact status and latches `DESYNC` in the
  policy state with no copy, fence, native-read reference or submit.

### 5.7 Deliberately not implemented / remaining limits

- No live hardware probe, no SceneKit native run, no driver bundle build/sign/install, no live sysctl,
  kill-switch, driver or GPU-probe operation. Current live state is outside this offline task and is
  not claimed unchanged (the coordinator separately reported a 13:07:09 watchdog hang and WindowServer
  crash with current `phxfb_zc_async=0`). Live acceptance is still blocked pending the section 6 probe
  plan.
- PR #244's Managed mirror is not on this base; `air.arg_unused` unused declared buffer slots (I4) are
  handled by the Item 285 offline contract (see `docs/item285-g2-unused-buffer-slots.md`).
- `ALIAS_SHADOW`/`ALIAS_TRUE` are not implemented; `ALIAS_HOST` is the implemented alias. The
  16-byte base/bound VA alignment, canonical/non-overflowing VA and declared-size/bounds checks (I5/I6)
  are implemented for Private G2 mirrors by Item 284.
- The A-side host alias still changes the RADV backing of an admitted Private buffer to host-visible
  system memory (same placement trade-off as P3, now gated). A true zero-copy physical alias remains
  future work.
- The earlier 11:28 WindowServer crash on the Wave 18B image, and the exact SceneKit pass-shape root
  cause of the P3 GPU hang, remain un-isolated.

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
- **1C offsets:** repeat 1B at 16-byte-aligned offsets 0, 16, 256, 4096 and the last valid 16-aligned
  offset; offsets 4/8/12 (and any other non-16-byte offset) must refuse `mask=0x10` with zero
  submissions.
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

- Owner approved the read-only A -> B mirror design and `ALIAS_HOST` (userland only; accepted
  memory-placement change for admitted Private buffers). `ALIAS_TRUE` remains future work requiring
  owner approval for kernel/Phx/RADV import work.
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
- `src/nmplugin/nvmtl_native_render_g2_runtime.c` (PS/VS/IBO private validation),
  `src/nmplugin/nvmtl_native_render_g2_runtime.h` (refusal masks and capture fields),
  `src/nmplugin/nvmtl_g2_private_mirror.h` (Item 275 A-authoritative mirror policy),
  `src/nmplugin/nvmtl_native_buf_coh.h` (general coherency), `src/nmplugin/NVMTLDevice.m` (buffer
  creation), `src/nmplugin/nvmtl_vk.c` (G2 commit, mirror creation/coherency wiring),
  `src/nmplugin/nvmtl_native_async.c` (timeout/transport), `src/nmplugin/NVMTLEventSync.m`
  (RADV boundaries).
- `tests/test_g2_private_mirror.c` (Item 275 policy/coherency offline suite) and
  `tests/test_item275_private_buffer_g2_contract.py` (contract + executable model).
