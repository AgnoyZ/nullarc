# Item 287 — ordered Managed MTLBuffer VMID-B snapshot mirror for SceneKit 1x G2 (offline)

- **Status:** offline implementation and offline-only tests. No live deployment, no GPU/hardware
  probe, no kext/driver install, no EFI/NVRAM/sysctl change, no reboot.
- **Frozen gates:** `NVMTL_RENDER_G2_PRIVATE_BUF` and `NVMTL_AIR_COMPILER_GFX_TEX_EXT` remain
  exact-`"1"` default-OFF; `NVMTL_RENDER_G2_MANAGED_BUF` is a separate exact-`"1"` default-OFF gate
  requiring the existing G2 opt-in. Compute P3 semantics are unchanged and never unlock G2 Managed
  or Private admission. Native-write refusal, NULL command-buffer guards, the Wave32 compute interlock, Item 284 16-byte/canonical
  validation and Item 285 unused-slot filtering are preserved; the G2 unsupported-state refusal mask
stays `0x10`; `kKextBuild` stays `36`.

## Why not PR #244 c54fe37

PR #244 added a bind-time `memcpy` from the Managed CPU shadow into the VMID-B BO
(`nvmtl_g2_sync_managed_native_buf`). That copy has no ordering with prior RADV or native
references: SceneKit reuses buffers across frames, so a bind-time copy can overwrite B while a
previous native submission still reads it, and it cannot prove the shadow matches the RADV VMID-A
state when RADV may have written the buffer. Item 287 does **not** port that helper.

## Contract

`src/nmplugin/nvmtl_g2_managed_mirror.h` is a pure-C policy state machine (no allocation, I/O,
locks or GPU calls) used by the driver and driven directly by ASan/UBSan tests.

- **Authority:** the RADV VMID-A backing (`_b`) and the Managed CPU shadow (`_shadow.map`, the
  existing `didModifyRange:`/`nvmtl_managed_flush()` upload source) stay authoritative for RADV.
  VMID-B is a read-only snapshot mirror for native G2; there is no B -> A copy and no shadow
  overwrite from B.
- **Ordered snapshot / ownership:** a shadow -> B snapshot is permitted only when
  `radv_refs == 0 AND native_read_refs == 0`, the owner is alive and both host aliases exist. The
  copy covers the whole logical length, followed by a full host memory fence, and only then is the
  native read reference acquired and the state marked `CLEAN`. A fence failure latches sticky
  `DESYNC` and never acquires the reference. A pending snapshot returns transient `BUSY` while any
  prior reference is live; the driver waits on its existing condition before retrying.
- **States:** `EMPTY`, `CLEAN` (B matches the last ordered shadow snapshot), `SNAPSHOT` (shadow
  changed; exclusive refresh required), `DESYNC` (sticky fail-closed until the buffer is recreated).
- **RADV boundary:** `before_radv` drains in-flight native reads, then takes a RADV reference; no
  copy happens at the boundary. `after_radv` drops the reference; a failed submission or any
  potentially writing RADV submission (`radv_wrote != 0`) makes VMID-A/shadow ownership ambiguous
  and latches sticky `DESYNC` (`NVMTL_G2_MMIRROR_ERR_RADV_AMBIGUOUS`). Only a positively proven
  read-only successful release keeps the state usable. `abort_radv` drops the reference without
  changing ownership.
- **Native writes refused:** a CPU touch of B, a CPU upload through the native path, or a native
  fill on a Managed snapshot mirror is refused and latches sticky `DESYNC`; the shadow and B bytes
  are untouched. CPU updates use the Managed `didModifyRange:` path, which marks the snapshot
  stale (`nvmtl_vk_native_buf_g2_managed_shadow_modified`) and never copies at bind time.
- **Validation:** bound VS/PS/IBO slices enforce the Item 284 contract: 16-byte aligned base and
  bound VAs, canonical 48-bit VAs, non-overflowing declared-size/offset arithmetic, declared span
  containment and mirror size/capacity consistency. Every refusal latches sticky `DESYNC`.
- **Item 285:** commit acquisition continues to use the filtered live-slot native-buffer view;
  explicit `air.arg_unused` declared slots and undeclared extra bound slots never acquire or refresh
  a Managed mirror.

## Driver wiring (default-OFF)

- `NVMTLDevice.m`: a plain Managed buffer (`_shadow.map` and `_b.buf`) gets the mirror only when
  `NVMTL_RENDER_G2_MANAGED_BUF=1` in a G2-opted process. The settled shadow seeds B once at
  creation; `NVMTL_MANAGED_SYSMEM`, Shared, Private and P3 paths are unchanged.
- `nvmtl_vk.c`: new gate, creation/accessors, ordered acquire/release, RADV before/after/abort,
  owner release and refusal branches. All state transitions use the existing `g_native_buf_lock`
  mutex, condition variable and `__atomic_thread_fence(__ATOMIC_SEQ_CST)`; no new synchronization
  primitive is invented.
- `NVMTLObjects.m`: capture marks managed slots and IBOs (no copy), and `didModifyRange:`
  marks the snapshot stale. `contents` still returns the Managed shadow.
- `nvmtl_native_render_g2_runtime.c/.h`: managed slot/draw fields, `mark_managed_mirror()`, and
  fail-closed VS/PS/IBO validation. Private validation is unchanged.

## Offline verification

- `tests/test_g2_managed_mirror.c` (ASan/UBSan): gate/eligibility, sticky init/binding rejects,
  clean reads without recopy, shadow-change snapshot ordering, fence failure, RADV read-only vs
  write/failed/abort boundaries, native-write refusal, owner release.
- `tests/test_item287_managed_g2_contract.py`: source contract and executable model for snapshot
  ordering, DESYNC, Managed/Private gate interaction, and SceneKit `commonprofile` fixtures
  (`VS buffer_unused_mask=0x4`, `PS buffer_unused_mask=0x36`, Managed sizes `262144`, `39200`,
  `13824`, `37632`, `8712`, Shared `256`, Private `262144`).
- No hardware/GPU execution or live-state writes were performed.
