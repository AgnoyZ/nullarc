# VCN 4.0.2 Dynamic GPUVM BO Design (Option C)

Status: **Stage 1, Stage 2, and Stage 3C-2 root-cause fix implemented and offline-verified**. Nothing
here was installed, loaded, or submitted to the GPU. Stage 1 landed on `origin/main` via PR #67
(`43ec885`); Stage 2 landed via PR #69 (`72e9d17`); the Stage 3C-2 MC-identity VA + timeout latch +
encoder token fix is on branch `AgnoyZ/vcn-gpuvm-mc-identity-fix`. `kKextBuild` stays **36**
(`src/phxbringup/v2/PhxV2Tables.h:26`). Stage 1 evidence is in §8; Stage 2 evidence is in §9; Stage
3C-2 root-cause fix details are in §10.

---

## 1. Executive Summary & 4K HEVC Main10 Budget Math

### 1.1 Current architecture in one page

The VCN 4.0.2 decode stack is split into three layers:

| Layer | Where | What it does today |
|---|---|---|
| Kernel VCN device | `src/phxbringup/core/vcn/vcn_device.{h,cpp}` | Validates ABI calls, owns the single unified ring, contexts, quotas, MMHUB VMIDs (`8+(slot&7)`), fences, timeouts. `Device::create`/`submit` call the shell's `Backend`. |
| Kernel shell hardware backend | `src/phxbringup/v2/PhxBringupService.{h,cpp}` (`VcnHw`, `PhxBringupService.h:303-416`) | SMU VCN power, DPG SRAM boot (`dpgBoot`, `powerUp`), DPG teardown (`dpgStop`, `powerDown`), MMHUB context programming (`programMmhubVmid`, `:2759-2780`), one contiguous coherent arena pool and its 4-level page table (`CoherentPageTable`), copy path (`arenaCopySys`, `:3031-3097`). |
| User-space transport/plugin | `src/vcn/phx_vcn_userclient_transport.{h,cpp}`, `src/vcn/phx_vcn_*`, `src/nmplugin/phxvcnvt_*` | Builds Mesa-shaped VCN messages/IBs (`phx_vcn_session.cpp`), allocates buffers through a `Transport`, submits the IB, reads back decoded frames. `PhxBringupVcnTransport` runs over selectors 120..127. |

The live path is **coherent all-MC** (`PHXN_VCN_F_COHERENT_MC`, `PhxVcnABI.h:68`):

1. `VcnHw::initCoherentIdentity()` (`PhxBringupService.cpp:2855-2932`) reserves one contiguous pool
   (live: up to 128 MiB high-UMA slice; legacy fallback: 58 MiB BAR0 residual) and builds a
   kernel-owned 4-level page table (`core/vcn/vcn_coherent_pt.{h,cpp}`) mapping the pool's MC VA
   (`fbMcBase + off`) to its frame-buffer PA (`fbPhys + off`) plus the kernel fence page.
2. `Device` assigns the context an MMHUB VMID in `8..15` and calls `Backend::programVmid`
   (`programMmhubVmid`), which writes `VM_CONTEXT<vmid>` and invalidates MMHUB ENG0.
3. `VCN_CTX CREATE` returns `arena_va` (MC base), `arena_bytes` and `PHXN_VCN_CTX_F_MC_ARENA`
   (`out.vmid` stays 0 for ABI compatibility).
4. The transport sub-allocates **every** buffer (session context, embedded messages/IT tables,
   bitstream, IB, all DPB surfaces, target surface) sequentially inside that one arena
   (`phx_vcn_userclient_transport.cpp:488-518`), keeps a CPU staging shadow and uploads/downloads
   through selectors 126/127.
5. `Device::submit` emits `INDIRECT_BUFFER(vmid 8..15, arena MC VA) + FENCE(fence MC VA) + TRAP + END`
   through `placeDecodeSubmissionMc` (`core/vcn/vcn_ring.cpp:104-167`), with no VM-flush prefix
   because every coherent context shares the one immutable kernel table root.
6. The kernel ring, stack, context, `fw_shared` and fence stay in kernel VRAM windows
   (`kVcnWindowsOff = 0x0C400000`, `PhxBringupService.cpp:2217`, `VcnHw::windows` `:2325-2342`); the
   ring is kernel-private (`RB_BASE` from DPG SRAM, not from a client pointer).

This is why the system has a hard 128 MiB ceiling: the kernel charges and allocates one contiguous
arena per context (`Device::ctxArenaBytes`, `vcn_device.cpp:30-38`,
`PHXN_VCN_MAX_MC_ARENA = 128 MiB`, `PhxVcnABI.h:56`), the device pool on the live stack is one such
128 MiB slice, and the user-space planner refuses every stream whose kernel charge cannot fit
(`src/vcn/phx_vcn_coherent_arena.h:224-261`).

### 1.2 Exact 4K HEVC Main10 P010 rejection point

For a 3840x2160 10-bit P010 stream (HEVC Main10, `dpbAlign = 64`):

- Linear P010 surface (`phx_hevc_vcn.cpp:91-105`, mirrored by `coherentSurfaceBytes`):
  pitch = alignUp(3840*2, 256) = 7680; aligned height = alignUp(2160, 64) = 2176;
  luma = 7680*2176 = 16,711,680; chroma = 7680*1088 = 8,355,840;
  **surface = 25,067,520 bytes (~23.91 MiB)**.
- Kernel per-slot frame charge (`Device::ctxArenaBytes` `vcn_device.cpp:30-38`, mirrored by
  `coherentKernelArenaBytes`): 3840*2160*3 = 24,883,200, already 4 KiB aligned;
  fixed = 128 KiB stack + 512 KiB context + 4 KiB fw_shared + 4 KiB fence + 4 KiB default ring =
  667,648 bytes; `charge(slots) = 667,648 + (slots + 1) * 24,883,200`.
- Client high-water (`coherentClientArenaBytes`, `phx_vcn_coherent_arena.h:203-222`): session
  context 128 KiB + codec hardware context + embedded 4 KiB + bitstream floor 64 KiB + IB 4 KiB +
  `(refs + 2)` surfaces (refs+1 DPB-capable slots incl. current, one output/target) + 64 KiB IO
  margin. HEVC Main10 hw context (`:158-167`) = `522,240*refs + 100,352`:
  refs=2 -> 1,144,832; refs=3 -> 1,667,072; refs=4 -> 2,189,312; refs=8 -> 4,278,272.
  Fixed non-surface client bytes = 270,336.

| Case | Client high-water | Kernel charge candidates @128 MiB pool | Planner result |
|---|---:|---|---|
| 4K Main10, refs=2 | 101,685,248 (4 surfaces) | slots=3: 100,200,448 (< need); slots=4: 125,083,648 | Falls to slots=4 (`coherentDpbSlotsForStream` returns 4) — accepted |
| 4K Main10, refs=3 | 125,337,600 + 1,667,072 + 270,336 = **127,275,008** (5 surfaces) | slots=4: 125,083,648 (< need); slots=5: 149,966,848 (> 134,217,728) | **0 -> rejected** |
| 4K Main10, refs=4 | 150,405,120 + 2,189,312 + 270,336 = **152,864,768** (6 surfaces) | slots=4: 125,083,648; slots=5: 149,966,848 | **0 -> rejected** |
| 4K Main10, refs=6 | 200,540,160 + 3,233,792 + 270,336 = **204,044,288** (8 surfaces) | max charge in pool is slots=4 | **0 -> rejected** |
| 4K Main10, refs=8 | 250,675,200 + 4,278,272 + 270,336 = **255,223,808** (10 surfaces) | max charge in pool is slots=4 | **0 -> rejected** |

The first rejection occurs in `src/nmplugin/phxvcnvt_decoder.mm:665-677`
(`decoderStartSession` calls `coherentDpbSlotsForStream(...) == 0 -> kVTVideoDecoderUnsupportedDataFormatErr`)
and again in `src/vcn/phx_vcn_vt_backend.mm:204-213` (`configureReal` returns `-ENOMEM`). At 128 MiB
the kernel can charge at most 4 full P010 slots, so any 4K Main10 stream whose SPS requires >= 3
reference/output slots (the common refs=4..8 case, ~160-210 MiB of DPB/target surfaces in the
decoder) is refused before `VCN_CTX CREATE`; VideoToolbox then falls back to software. With the
legacy 58 MiB pool, 4K Main10 refs=2 is refused as well.

4K VP9/AV1 are similarly ceiling-bound: the 4K 10-bit VP9 client high-water is ~261.9 MiB and AV1
~287.4 MiB (`docs/VCN-AV1-VP9-AND-BENCH-REPORT.md`; `tests/test_phx_vcn_coherent_arena.cpp:295-318`),
and even 4K 8-bit VP9/AV1 with 8 refs need ~136/162 MiB. Multi-stream decode is bounded by the
single 128 MiB device pool and the per-connection 128 MiB quota (`vcn_device.cpp:454`).

### 1.3 Target of Option C

Replace the fixed contiguous arena with **kernel-managed dynamic per-BO GPUVM pages**:

- One kernel-owned, mutable 4-level VCN page table root (the proven `CoherentPageTable` /
  `phx::vm::Space` walk) shared by all VCN contexts and mapped under the same MMHUB VMIDs 8..15.
- Each `Transport::allocate` (session/hw context, embedded, bitstream, IB, every DPB surface, every
  target surface) becomes an independent VCN GPUVM BO: a kernel-allocated range (high-UMA carve-out
  by default, system-page scatter-gather fallback) mapped at a kernel-assigned GPU VA. No per-slot
  slab, no 128 MiB per-context charge, no single contiguous pool.
- The user-space decoder/session layer does not change its allocation shape: it already calls
  `Transport::allocate`, gets `Buffer.va` / `Buffer.cpu`, writes CPU shadow bytes via
  `flushCpuWrites` and reads decoded pixels via `readback`. The transport maps those calls to the
  new BO selectors when the dynamic mode is selected.
- Target budget for 4K Main10: ~150 MiB (refs=4) to ~255 MiB (refs=8) of BO backing, drawn from
  the admitted high-UMA pool (~3776 MiB on the documented live 780M geometry) with fail-closed
  per-connection/per-device quotas.
- The existing coherent 128 MiB arena path remains intact as the fallback and kill-switch target.

Non-negotiable constraints carried through this design:

- `kKextBuild` remains `36` (`PhxV2Tables.h:26`); `debug.phx_vcn_gpuvm` defaults to **0**.
- `VcnHw::powerDown` keeps `FW_QUEUE_DPG_HOLD_OFF` in `sq.queue_mode` byte 1 (`2u << 8`,
  `PhxBringupService.cpp:2695-2702`); `VcnHw::dpgStop` clears only `UVD_PG_MODE (0x4u)` preserving
  `0x101` and performs no non-DPG RMW under DPG (`:2498-2557`).
- No MMHUB-global register writes, no ENG16 access, no `initMmhubOnce` (the Stage 5F hard-reset
  history is encoded in the comments at `v2/PhxBringupService.cpp:2604-2608` and
  `core/vcn/vcn_ring.h:64-69`).
- No Apple private identifiers, no private paths, no live mutations in Stages 1-2.

---

## 2. Hardware Contract (Phoenix VCN 4.0.2 + MMHUB v3.0.1)

### 2.1 What the kernel already wires (exact symbols)

- **VCN power/DPG**: `VcnHw::powerUp` (`PhxBringupService.cpp:2559-2678`) sets
  `UVD_POWER_STATUS = STALL_DPG | UVD_PG_MODE | UVD_PG_EN (0x105)`, runs `dpgBoot` (`:2419-2497`),
  programs the unified queue via DPG SRAM and performs the relative 64-dword ringtest. `powerDown`
  (`:2680-2713`) sets `FW_QUEUE_DPG_HOLD_OFF` in the `fw_shared` byte at offset 16+1, runs
  `dpgStop` and `smuPower(false)`. Dynamic BOs do not touch any of this; the power path is reused
  verbatim.
- **Ring windows**: `kVcnWindowsOff = 0x0C400000` (`:2217`), stack 128 KiB, context 512 KiB,
  `fw_shared` 4 KiB, ring (`PHXN_VCN_DEFAULT_RING_DW = 1024` = 4 KiB), fence 4 KiB. `VcnHw::kernelRing`
  (`:2715-2731`) returns the ring kernel VA/MC and fence MC. The ring/fence are kernel-private.
- **Unified ring packet**: `placeDecodeSubmission` (`core/vcn/vcn_ring.cpp:64-102`, legacy GPUVM:
  24-dword MMHUB VM-flush prefix + `INDIRECT_BUFFER` body) and `placeDecodeSubmissionMc`
  (`:104-167`, coherent: 11-dword body, no prefix). Both compose `PhxVcnQueue.h`:
  `INDIRECT_BUFFER` opcode `0x2` is 5 dwords `[opcode, vmid, addr_lo, addr_hi, ib_dwords]`
  (`PhxVcnQueue.h:262-268`), `FENCE` opcode `0x3` is `[opcode, fence_lo, fence_hi, seq]`,
  `TRAP` `0x4`, `END` `0x1`. `encode_unified_submission` rejects VMIDs outside `8..15`
  (`PhxVcnQueue.h:239`, `kVmidMin=8`, `kVmidMax=15`).
- **IB contents**: the transport prepends the 4-dword `RADEON_VCN_SIGNATURE` package
  (`phx_vcn_userclient_transport.cpp:858-870`) and the decode IB itself is the Mesa unified-queue
  command set built in `phx_vcn_session.cpp` (engine-info header, decode-buffer package with 64-bit
  hi/lo buffer addresses for msg/DPB/target/session/bitstream/IT, codec message and IT tables).
  The legacy non-unified `VCN_DEC_KMD_CMD`/`RB_IB_CMD` path is not used and is not part of this
  design; every address inside the decode package is a 64-bit address translated under the packet's
  `vmid`.
- **MMHUB context registers** (`core/vcn/vcn_ring.h:44-63`, verified against Linux
  `mmhub_3_0_1_offset.h`, all segment 1 = `0x1A000`):
  - `MMVM_CONTEXT0_CNTL = 0x1A740 + vmid`; value `0x7` (enable context, 4-level page-table depth,
    4 KiB blocks).
  - `MMVM_CONTEXT0_PAGE_TABLE_BASE_ADDR_LO32/HI32 = 0x1A7AB/0x1A7AC + 2*vmid`; written as
    `rootPhys | 3` (`VALID | SYSTEM`, because the table root is host RAM).
  - `MMVM_CONTEXT0_PAGE_TABLE_START_ADDR_LO32/HI32 = 0x1A7CB/0x1A7CC + 2*vmid` = 0.
  - `MMVM_CONTEXT0_PAGE_TABLE_END_ADDR_LO32/HI32 = 0x1A7EB/0x1A7EC + 2*vmid` = `0xFFFFFFFF` / `0xF`
    (covers the full 48-bit range, including `fbMcBase + off = 0x80_0C60_0000` and any 1-4 TiB
    dynamic VA region).
  - `MMVM_INVALIDATE_ENG0_SEM = 0x1A751`, `REQ = 0x1A763`, `ACK = 0x1A775`; request word
    `0x00F80000 | (1u << vmid)` (`kMmhubInvReqBase`, mirroring Linux
    `mmhub_v3_0_1_get_invalidate_req`).
  - `PhxBringup::VcnHw::programMmhubVmid` (`PhxBringupService.cpp:2759-2780`) already performs this
    exact sequence: base lo/hi (`|3`), CNTL, start lo/hi, end lo/hi, `SEM=1`, `REQ`, poll `ACK` for
    the vmid bit, `SEM=0`.
  - **Never touched**: MMHUB-global `L2_CNTL`/`L2_CNTL2`/aperture/L2 TLB registers
    (`vcn_ring.h:70-88`, Stage 5F hard-reset history), and ENG16 (`0x1A761/0x1A773/0x1A785`), which
    belongs to the display zero-copy path (`PhxAccel`).
- **Page-table format**: 4-level walk, 48-bit VA, shifts 39/30/21/12
  (`core/phx_vm.h:44-48`). Directory entries are `child | 7` (`VALID | SYSTEM | SNOOPED`, no
  BFS/translate-further). Leaf policies (same as `phx::vm::encode` in `core/vm/mtype.cpp`):
  - `kLocalRw` = VALID|EXEC|READ|WRITE|MTYPE4 (`0x71` low bits + MTYPE `4 << 48`) for frame-buffer /
    high-UMA pages (`PhxUmaPool.h:280-284`, `encodePagePte` `:428-437`; live coherent pool PTEs);
  - `kSysPage` = VALID|SYSTEM|SNOOPED|EXEC|READ|WRITE|MTYPE4 (`0x77` + MTYPE4) for host system pages
    (`PHX_OS_MEM_SYS_PAGES`, resolved per page via `phx_os_mem_info`).
  The MMHUB walker accepts both; Stage 8B/10A proved this on the live 780M for the coherent table
  (kLocalRw host-RAM/UMA spans and the kLocalRw fence page), and the GCVM path proves the same PTE
  encoder for client Spaces (`core/vm/gpuvm.cpp`). GCVM and MMHUB are **separate hubs with separate
  register blocks and invalidation engines** (GCVM: `0x28E8/0x2953/0x2973/0x2993`, invalidation
  engine 17 in `core/vm/tlb.cpp`; MMHUB: segment `0x1A000`, ENG0 above), but they use the same
  four-level PTE layout in this driver. `phx::vm::Space` (`core/vm/gpuvm.cpp:1-320`) can therefore
  be the walk/table engine for a VCN MMHUB table; only the context-program and invalidation
  register sequence is MMHUB-specific.

### 2.2 Why the legacy GPUVM path is not reused as-is

The existing `PHXN_VCN_F_GPUVM` path (`doVcnCtx` `PhxNativeClient.cpp:654-684`) points
`CtxInfo.pageTableBase` at the client's GCVM `Space` root (`sp->rootPhys` from `vmidAlloc` /
`spacePrepare`), and `placeDecodeSubmission` emits a 24-dword VM-flush prefix plus
`INDIRECT_BUFFER(vmid, client VA)`. The repository records this as "the known-unfetchable one on
this bring-up (the VCN fetches the IB untranslated, so a GPU VA IB never retires)"
(`phx_vcn_userclient_transport.cpp:310-316`, `docs/STAGE6E-COHERENT-ALL-MC.md:7-12`). Concrete
reasons this path must not be the base for Option C:

1. **Fence page is not in the client Space.** `Device::submit` passes `fenceGpuVa_` =
   `fbMcBase + fenceOff_` (kernel VRAM MC address) into `FENCE` (`vcn_ring.cpp:88,95,152-155`);
   the client `Space` maps only RADV BOs, never that kernel page. The coherent table explicitly
   adds the fence page as a span (`initCoherentIdentity`, `PhxBringupService.cpp:2907-2913`);
   any new VCN page table must do the same.
2. **Client Space lifecycle and policy coupling.** A RADV/Sys BO mapped with `kSysPage` or high-UMA
   `kLocalRw` is owned by the connection's `BoTable`/`Space`, tied to `gpuReady()` (`BoTable::map`
   `bo_table.cpp:532`, `ibCovered` refuses high-UMA `Backing::Uma` for CP fetch at `:595`), and
   the MMHUB VMID is drawn from the same numeric range `8..15` as coherent contexts while
   `Device` may share one VMID between device slots (`slot & 7`). The legacy path reprograms
   `VM_CONTEXT<vmid>` out-of-band under the Device lock when a context shares that VMID with a
   different Space root, which can race in-flight VCN work on the old root; the coherent path
   avoids this only because all contexts share one immutable root.
3. **The documented live-proven shape is a single kernel root + a programmed VMID.** Stage 8B
   (`b7a2147`) introduced `CoherentPageTable` and programmed MMHUB VMID 8..15 with its root; it
   works live with `INDIRECT_BUFFER(vmid, MC VA)`. Option C should keep that exact hardware shape
   and only make the kernel table mutable and the BOs dynamic.

Therefore the design uses a **single kernel-owned VCN page table root** (shared by coherent and
dynamic contexts), initialised with the existing coherent arena/fence spans and extended with
dynamic BO spans. All VCN contexts continue to run under their Device-assigned MMHUB VMID
`8 + (slot & 7)` pointing at that one root; no per-submit VMID switching and no ring VM-flush
prefix are introduced.

### 2.3 VMID selection, packet shape and fence mapping for the new mode

- **VMID selection**: keep `kClientVmidFirst=8`, `kClientVmidLast=15`, `vmid = 8 + (slot & 7)`
  (`vcn_device.cpp:472`), `Ctx::pageTableBase = backend_->coherentPtRoot()` (renamed
  `vcnVmRoot()`); `mmhubStaleLocked()` / `reprogramLive()` continue to cache and re-program the
  one root after power-up. Coherent and dynamic contexts can share a VMID safely because their
  root is identical. Reusing the client's GCVM VMID/Space is explicitly rejected for the reasons
  above. A per-context table with a dedicated VMID is left as a future hardening option only after
  VMID-switch serialization is proven on silicon.
- **Unified Queue IB encoding**: dynamic contexts reuse the coherent body shape from
  `placeDecodeSubmissionMc` (`vcn_ring.cpp:104-167`):
  `INDIRECT_BUFFER(vmid, gpu_va_of_ib, ib_dwords)` — where `gpu_va_of_ib` is the kernel-assigned
  BO VA translated through the VCN table — followed by `FENCE(fence_gpu_va, seq)`, `TRAP`, `END`
  and 64-dword alignment padding. No `REG_WRITE`/`REG_WAIT` packet is added to the ring. This is
  the same packet class that the live coherent path proves, with the only difference being that
  the IB/data/fence addresses are dynamic GPUVM VAs mapped in the same table instead of arena MC
  addresses. The fence page is mapped at its existing `fbMcBase + fenceOff_` VA in the shared
  table so `fenceGpuVa_` remains valid.
- **Data pointers**: every pointer in the decode IB (session context, embedded messages, IT,
  bitstream, DPB slots, decode target) is the `va` returned by the new BO selector; all are
  translated by the packet's VMID through the shared VCN table.
- **IB cache coherency**: CPU uploads through the BO copy selector; the kernel writes with
  `PHX_OS_CACHE_WB_INV` / `PHX_OS_CACHE_FLUSH_LINE` as appropriate (see 3.5); the ring/wptr kick
  path keeps the existing `hdpFlush` + `UVD_RB_WPTR` sequence in `VcnHw::kick`
  (`PhxBringupService.cpp:2733-2746`).

### 2.4 TLB invalidation and page-table mutation sequence

For a dynamic BO map/unmap:

1. Mutation of leaf PTEs is performed by the proven `phx::vm::Space` walk after a lock-free
   `prepareRange`/chunk allocation (`gpuvm.cpp:40-111`); every PDE/PTE write is followed by
   `phx_os_cache_maint(PHX_OS_CACHE_FLUSH_LINE, ..., 8)` and an `mfence`. No table mutation happens
   while an in-flight VCN job references the affected range.
2. After the PTE writes are visible, invalidate MMHUB ENG0 for every VMID in `8..15` that currently
   has a live VCN context (or at minimum all VMIDs in the Context's active mask, to cover VA reuse):
   `SEM=1`, `REQ = 0x00F80000 | (1u << vmid)` per VMID (or the combined mask supported by the
   request register verified in Stage 1 tests), poll `ACK & (1u << vmid)`, `SEM=0`. Reuse
   `programMmhubVmid`/a dedicated `invalidateVcnVmid` helper with the existing bounded poll
   (`pollReg`, 100 us steps). Never touch ENG16 or MMHUB globals.
3. The MMHUB invalidation must be serialized with `Device::create`/`submit`'s `programVmid` calls
   (which currently run under the Device lock). The new BO commit/free path will perform the
   invalidation while holding the Device lock (the page-table walk itself and any blocking
   backing allocation happen before/after, never under a `phx_os_mutex` per `os_iface.h:9-12`).
4. Unmap/clear PTE lines and invalidate before returning a VA range to the allocator for reuse.
   A failed invalidation fails the BO operation closed (rolls back the mapping) rather than
   submitting with possibly stale translations.

---

## 3. Proposed Kernel + UserClient ABI (`PhxBringup`, `kKextBuild=36`)

### 3.1 Compatibility of Linux amdgpu / NootedRed memory model

| Linux amdgpu / NootedRed concept | This design |
|---|---|
| `amdgpu_vm` / `amdgpu_vm_bo` / page-table BOs (`amdgpu_vm.c`) | One kernel-owned VCN `VcnVmTable` (4-level, `phx::vm::Space` walk + `CoherentPageTable` span policy); per-connection VCN BO descriptors in `Device`/`VcnHw`. |
| VRAM / GTT scatter-gather BO backing (`amdgpu_ttm`, GART) | Primary: `UmaPool`/`HighUmaAllocator` per-BO allocation from the high-UMA carve-out (`PhxUmaPool.h:287-437`, `uma_pool.h:116`); fallback: `PHX_OS_MEM_SYS_PAGES` page-list mapped leaf-by-leaf (`mapPages`/`kSysPage`). |
| `amdgpu_vm_bo_map` / `amdgpu_vm_bo_update` | New selector 130 maps a BO at a kernel-assigned VA, with `prepareRange` + `mapEncoded`/`mapPages` and PTE flushes; selector 131 copies between the BO and a staging Sys BO. |
| `amdgpu_vmid_mgr` + `VM_CONTEXTx` + `mmhub_v3_0_1_get_invalidate_req` | Device MMHUB VMIDs 8..15; `programMmhubVmid` (`PhxBringupService.cpp:2759-2780`) / ENG0 invalidate; shared root avoids per-job VMID switching. |
| VCN unified queue `INDIRECT_BUFFER` with `vmid` (`vcn_v4_0.c` / `vcn_v4_0_3.c`) | `PhxVcnQueue.h` unified encoder; `placeDecodeSubmissionMc`-shaped body with the context VMID and BO VA. |
| GPU BO CPU map (`kmap`/GTT page tables) | Selector 131 staging copy over short-lived WB/WC alias for high-UMA BOs or kernel `kva` for Sys BOs (mirrors `arenaCopySys`, `PhxBringupService.cpp:3031-3097`). |
| NootedRed's scatter-gather GPUVM model (macOS out-of-tree AMD iGPU driver, not vendored here) | Same memory-model pattern adopted: every surface is an independent VA-mapped page-list/range allocation rather than one contiguous arena; only the pattern is borrowed, no code. NootedRed's exact branch symbols are not in this repository and will not be referenced as an implementation dependency. |

### 3.2 Additive ABI (no existing struct changes; selector numbers 120..127 untouched)

Add to `src/phxbringup/PhxVcnABI.h`:

```c
/* Capability bits (additive; existing HELLO/INFO bits unchanged) */
#define PHXN_HELLO_F_VCN_GPUVMB   (1u << 12)   /* request dynamic VCN GPUVM BO mode */
#define PHXN_INFO_VCN_GPUVMB      (1u << 10)   /* info.flags: dynamic VCN GPUVM BO mode usable */

/* Context input flag, mutually exclusive with F_GPUVM / F_MC / F_COHERENT_MC.
 * Complement of F_ENCODE is allowed (encoder and decoder both use this mode). */
#define PHXN_VCN_F_GPUVM_BO       (1u << 4)
/* ctx_out.reserved output flag; out.vmid stays 0 for ABI compatibility like coherent mode. */
#define PHXN_VCN_CTX_F_GPUVM_BO   (1u << 1)

#define PHXN_SEL_VCN_BO           130u  /* create/free/query one VCN GPUVM BO (struct in/out 64 B) */
#define PHXN_SEL_VCN_BO_IO        131u  /* copy between a VCN GPUVM BO and a connection Sys BO (56 B) */

#define PHXN_VCN_BO_OP_CREATE     1u
#define PHXN_VCN_BO_OP_FREE       2u
#define PHXN_VCN_BO_OP_QUERY      3u
#define PHXN_VCN_BO_F_EXEC        (1u << 0)  /* IB code fetch allowed (IB BO only) */
#define PHXN_VCN_BO_F_READ        (1u << 1)
#define PHXN_VCN_BO_F_WRITE       (1u << 2)
#define PHXN_VCN_BO_F_NO_HIGH_UMA (1u << 3)  /* force SYS_PAGES backing (diagnostics/tests) */
#define PHXN_VCN_MAX_BO_BYTES     (512ull << 20)
#define PHXN_VCN_BO_CTX_CAP       (1ull << 30)   /* per-context dynamic BO bytes */
#define PHXN_VCN_BO_CONN_CAP      (2ull << 30)   /* per-connection dynamic BO bytes */
#define PHXN_VCN_BO_IO_MAX        (32u << 20)    /* one selector-131 call */

struct phxn_vcn_bo {
    uint32_t abi;          /* PHXN_VCN_ABI */
    uint32_t handle;       /* VCN context local handle 1..8 */
    uint32_t op;           /* CREATE / FREE / QUERY */
    uint32_t flags;        /* PHXN_VCN_BO_F_* (CREATE) */
    uint64_t size;         /* CREATE in: requested bytes; out: allocated bytes */
    uint64_t alignment;    /* CREATE: 0 (4 KiB default) or power of two 4 KiB..2 MiB */
    uint64_t va;           /* out: GPU VA in the VCN page table (0 on failure) */
    uint32_t bo_handle;    /* out CREATE / in FREE, QUERY */
    uint32_t status;       /* out phx::Status */
    uint32_t reserved[4];  /* input MUST be zero */
};
static_assert(sizeof(struct phxn_vcn_bo) == 64, "phxn_vcn_bo is 64 B");

struct phxn_vcn_bo_io {
    uint32_t handle;           /* VCN context local handle */
    uint32_t op;               /* 1 = BO_TO_STAGING (readback), 2 = STAGING_TO_BO (upload) */
    uint32_t bo_handle;        /* VCN GPUVM BO handle from selector 130 */
    uint32_t staging_handle;   /* this connection's Sys BO handle (selector 3) */
    uint64_t bo_offset;        /* 4-byte aligned offset inside the VCN BO */
    uint64_t staging_offset;   /* 4-byte aligned offset inside the staging BO */
    uint32_t bytes;            /* 1..PHXN_VCN_BO_IO_MAX */
    uint32_t status;           /* out phx::Status */
    uint32_t copied;           /* out: bytes copied */
    uint32_t reserved[3];      /* input MUST be zero */
};
static_assert(sizeof(struct phxn_vcn_bo_io) == 56, "phxn_vcn_bo_io is 56 B");
```

Notes:

- `PHXN_VCN_ABI` stays `1`; ABI minor `12` is unchanged. Old kernels reject unknown context flags
  with `BadArgument`/`Unsupported` (see `Device::validateCtxIn`, `vcn_device.cpp:60-73`), which is
  the same signal the transport already uses for the additive coherent flag fallback.
- `phxn_vcn_ctx_out.arena_va/arena_bytes` are 0 for dynamic contexts (no arena); `reserved` carries
  `PHXN_VCN_CTX_F_GPUVM_BO`. `out.vmid` remains 0 (kernel-internal MMHUB VMID 8..15).
- Selector 131 is the BO analogue of selector 127 (`phxn_vcn_bulk_io`, `PhxVcnABI.h:172-201`): it
  takes a user-space staging Sys BO that the shell pins through `BoTable::pinSys` (same lock
  discipline as `doVcnBulk`, `PhxNativeClient.cpp:820-854`) so no kernel pointer or physical address
  crosses the boundary, and the bulk copy moves up to 32 MiB in one call. A 4K P010 surface
  (25,067,520 B) fits one call.
- Limits and quotas are additive constants; the pool itself is bounded by the high-UMA pool free
  bytes (and device memory).

### 3.3 Kernel page-table and BO ownership design

New pure core files (picked up automatically by `src/phxbringup/v2/build.sh` and the Makefile's
`core/vcn/*.cpp` wildcard):

- `src/phxbringup/core/vcn/vcn_vm.{h,cpp}` — `VcnVmTable`:
  - Wraps a `phx::vm::Space` walk (or extends `CoherentPageTable` with the same `phx::vm` encode
    policy) and owns the single root.
  - Static initialisation maps the coherent arena span (if a candidate pool was reserved) and the
    fence page span; if no coherent pool is available the root is still built with the fence span
    so dynamic mode is not disabled by a coherent-pool refusal.
  - `prepareRange(va, bytes)` (lock-free, allocates 64 KiB CONTIG table chunks, may sleep per
    `os_iface.h`), `mapLocal(va, phys, bytes)` (high-UMA contiguous span, `kLocalRw`),
    `mapSys(va, mem, off, bytes)` (`kSysPage`, scatter-gather per page), `unmap(va, bytes)` (clears
    leaves + flushes lines). Each map validates page alignment, 48-bit bounds, non-overlap and
    table budget; rollback clears the whole requested range on any failure.
  - `VcnVaAllocator` (pure, host-tested): allocates non-overlapping 4 KiB-aligned VAs from a fixed
    dynamic VA window (suggested base `0x0000_0100_0000_0000`, 1 TiB, well inside the 48-bit range
    and disjoint from `fbMcBase + off` coherent addresses and from any client `Space` VA), with
    first-fit reuse, coalescing and overflow checks. It never hands out the fence or coherent span
    addresses.
- `src/phxbringup/core/vcn/vcn_gpuvm.h` (pure policy/limits): mode validation, quota constants,
  alignment helpers and a shared client budget helper (mirroring `src/vcn/phx_vcn_coherent_arena.h`
  formulas) for tests and diagnostics.

`VcnHw` owns the backing registry and hardware operations (prototype route in
`PhxBringupService.h:303-416`):

```c
struct VcnBo {
    bool used = false;
    uint32_t id = 0;             // Device/kernel token (never exposed raw)
    bool highUma = false;        // true: UmaPool allocation; false: PHX_OS_MEM_SYS_PAGES
    uint64_t va = 0;             // assigned GPU VA in VcnVmTable
    uint64_t bytes = 0;
    phx::uma::HighUmaAllocator::Allocation uma{};   // highUma
    phx_os_mem *mem = nullptr;   // !highUma
};
```

`VcnHw` additions:
- `initVcnIdentity()` refactors `initCoherentIdentity()` so the root (with fence span) exists
  before any create even if the coherent pool failed; `vcnVmRoot()` exposes its physical root.
- `Backend` gains defaults that fail closed (`Status::Unsupported`):
  - `virtual Status gpuVmMap(uint32_t id, uint64_t bytes, uint64_t align, uint32_t flags, uint64_t *vaOut, uint64_t *bytesOut)` — **must be called with no Device lock**; allocates backing (`d->uma_.alloc(kVcnGpuVmOwnerId, ...)` when UMA mode >= 1 and not `NO_HIGH_UMA`, else `phx_os_mem_alloc(PHX_OS_MEM_SYS_PAGES, ...)`), allocates VA, prepares page-table chunks, maps PTEs, flushes; may sleep. High-UMA allocations are zeroed by `UmaPool::alloc`/`HighUmaAllocator`.
  - `virtual Status gpuVmUnmap(uint32_t id)` — clears PTEs + flushes under a non-blocking table gate (no allocation), then frees the backing outside all mutexes (`UmaPool::free` waits/quarantines; `phx_os_mem_free`); may sleep.
  - `virtual Status gpuVmCopy(uint32_t id, uint64_t offset, void *buf, uint32_t bytes, bool toVm)` — bounded copy; high-UMA BOs use a refactored `physCopyRange(basePhys, offset, ...)` built from the existing `arenaCopySys` chunk logic (short-lived `PHX_OS_MEM_WB_ALIAS`/`WC_ALIAS` windows of ≤4 MiB with `PHX_OS_CACHE_WB_INV`/`PHX_OS_CACHE_FLUSH_LINE`, `PhxBringupService.cpp:3031-3097`); Sys BOs copy through the kernel `kva` (with explicit cache maintenance if the platform requires it, matching `flushBos` at `PhxNativeClient.cpp:940-948`). Must be called without the Device lock; a generation/pin check prevents copy racing free.
  - `virtual Status gpuVmInvalidate(const uint32_t *vmids, uint32_t count)` — MMHUB ENG0 invalidation for the listed VMIDs, called under the Device lock by the BO commit/free path so it serializes with `programVmid`.
  - `virtual uint64_t vcnVmRoot() const { return 0; }` — replaces/aliases `coherentPtRoot()`.

`Device` additions (`core/vcn/vcn_device.{h,cpp}`):
- `Ctx` gains `bool gpuVmBo`, `uint32_t boPins`, `uint32_t boCount`; a device-wide BO table
  (`PHXN_VCN_MAX_TOTAL_BO`, e.g. 256) holds `{used, id, connId, ctxHandle, va, bytes, flags, pending}`.
  The Device is the authority for connection ownership, quotas (`PHXN_VCN_BO_CTX_CAP`,
  `PHXN_VCN_BO_CONN_CAP`), generation/token matching and IB range validation; the shell is the
  authority for physical backing and page-table mapping.
- Two-phase BO create:
  1. `Device::boReserve(connId, handle, size, align, flags, &token)` under the Device lock:
     validates the context belongs to `connId`, is mode `gpuVmBo`, the gate is on, size/alignment
     are bounded, quotas allow; reserves a BO table slot/id and increments `boPins` so release waits;
     performs no blocking call.
  2. Shell (outside Device lock) calls `vcnHw_.gpuVmMap(token, size, align, flags, &va, &bytes)`.
  3. `Device::boCommit(connId, handle, token, va, bytes, &userBoHandle)` under the Device lock:
     if the VMID root cache is stale, ensures programmed; calls `backend_->gpuVmInvalidate` for the
     active VCN VMIDs (mask from `ctx_`); publishes the BO with `bo_handle` (connection-local dense
     id, 1..N); decrements `boPins` and wakes release waiters. Any invalidation failure rolls back
     the mapping (outside lock) and returns the error.
  4. `Device::boAbort(...)` on step-2 failure removes the reservation and quota charge.
- Two-phase BO free: under Device lock detach the entry (refuse with `Busy` if any of this context's
  `inflightSeqs` has not retired, or mark it quarantine and only unmap/free after the fence passes —
  matching the BoTable zombie/quarantine pattern `bo_table.cpp:440-500`/`core/phx_vm.h`); clear PTEs
  + invalidate ENG0 while serialized; release backing outside the lock. On `release`/`clientClose`,
  drain the context's in-flight fence with the existing bounded wait before freeing; if it times
  out, quarantine the BO backings and fault the context/device rather than freeing DMA-live pages.
- `create`: accept `PHXN_VCN_F_GPUVM_BO` (mutually exclusive with `F_GPUVM`/`F_MC`/`F_COHERENT_MC`;
  combinable with `F_ENCODE`); require `info.vmid == 0 && info.pageTableBase == 0`; skip
  `arenaAlloc` and arena charge; require `backend_->vcnVmRoot()` non-zero; set
  `c->pageTableBase = backend_->vcnVmRoot()`, `c->vmid = 8 + (slot & 7)`; output
  `reserved = PHXN_VCN_CTX_F_GPUVM_BO`, `arena_va = arena_bytes = 0`, `vmid = 0`. Gate off ->
  `Unsupported` (fail closed, never silently switch modes in kernel).
- `submit`: mode branch `usesVcnVm = coherentMc || gpuVmBo`:
  - For `gpuVmBo`, validate `in.ib_va` is 4-byte aligned and `[ib_va, ib_va + ib_dwords*4)` lies
    inside a published BO owned by this `connId`/context with `PHXN_VCN_BO_F_EXEC`; else
    `BadArgument` before any ring byte. `covered` is ignored in this mode (no client Space).
  - Use `placeDecodeSubmissionMc` shape (no VM-flush prefix) with `c->vmid` and `in.ib_va`; keep
    `fenceGpuVa_` as the mapped fence VA.
  - Keep the existing `mmhubStaleLocked` / `programVmid` guard; because the root is shared it is
    normally a no-op after create.
- `reprogramLive` includes `gpuVmBo` contexts like coherent contexts; `ctxArenaBytes`/quota checks
  skip dynamic mode (BO quotas apply at selector 130).

### 3.4 Kernel shell / UserClient wiring

`src/phxbringup/v2/PhxNativeClient.{h,cpp}`:
- Dispatch `PHXN_SEL_VCN_BO -> doVcnBo`, `PHXN_SEL_VCN_BO_IO -> doVcnBoIo`.
- Replace `vcnCoherent_[PHXN_VCN_MAX_CTX+1]` bool with a small mode byte (0 legacy GPUVM, 1 coherent,
  2 dynamic GPUVM BO); `doVcnCtx` treats modes 1 and 2 as "no client GPUVM Space" (skip
  `ensureVmid`/`spacePrepare`, `CtxInfo` zero, `pageTableBase=0`); `doVcnSubmit` skips
  `ibCovered` for both.
- `doVcnBo`: shape-checks the 64-byte struct, resolves local handle -> Device handle, validates
  `abi`, op, zero reserved; for CREATE/FREE/QUERY obtains the connection-local BO handle under the
  Device's BO table. It calls the shell `PhxBringup::vcnBoCreate/Free/Copy` wrappers so the
  Device/shell lock split above is centralized. `doVcnBoIo`: shape-checks 56 bytes, validates op,
  offsets/bytes, pins the staging Sys BO with `table_.pinSys` under the BoTable lock, drops the
  BoTable lock, copies, unpins (exact selector-127 pattern `doVcnBulk`, `PhxNativeClient.cpp:820-854`;
  never nest the BoTable lock with the Device lock).
- `doHello` accepts `PHXN_HELLO_F_VCN_GPUVMB` in the request mask and grants it only when
  `owner_->gpuVmEnabled()` (sysctl gate on); `doQueryInfo` sets `PHXN_INFO_VCN_GPUVMB` when usable.
  Existing clients don't request the bit and are unaffected.
- Teardown: `clientClose`/`free` call `vcn().clientClose(connId_)` first (already first at
  `PhxNativeClient.cpp:79-81,103-105`); Device clientClose drains and frees all dynamic BOs of the
  connection, then `vmidFree` tears down the GCVM Space as before. Defensive: `VcnHw::destroyVcnVm`
  frees any remaining BO backings and table chunks; quarantined backings are never reused.

`PhxV2Tables.h`: add selectors 130/131 (and complete the already-shipped additive 126/127 rows in
the parity table) and update `tests/core/test_v2_abi_parity.cpp`'s expected count/ranges.

### 3.5 Gate, kill-switch and fallback policy

Add sysctls in `PhxBringup::registerVcnSysctls()` (`PhxBringupService.cpp:1946-1981`):

| Sysctl | Type | Default | Semantics |
|---|---|---|---|
| `debug.phx_vcn_gpuvm` | INT RW | **0** | 1 enables dynamic VCN GPUVM mode (selector 130/131 + `PHXN_VCN_F_GPUVM_BO`). 0 refuses with `Unsupported`/`BadArgument`; existing coherent/GPUVM paths unchanged. |
| `debug.phx_vcn_gpuvm_bos` | INT RD | 0 | live dynamic BO count (diagnostic) |
| `debug.phx_vcn_gpuvm_bytes` | QUAD RD | 0 | live dynamic BO bytes (diagnostic) |
| `debug.phx_vcn_gpuvm_faults` | INT RD | 0 | dynamic BO map/invalidate/fault refusals (diagnostic) |

Publish IORegistry properties in `publishVcnProps()` (`PhxBringupService.cpp:2248-2295`):
`phx-vcn-gpuvm` (0/1), `phx-vcn-gpuvm-pool-bytes` (admitted high-UMA free/capacity for planning),
`phx-vcn-gpuvm-bos`, `phx-vcn-gpuvm-bytes`. These are additive, outside the pinned 28-entry
`kProps` table.

Kill-switch chain (defense in depth):

1. `tools/launchd/phx-vcn.sh` honors `/Users/Shared/gpu/phxvcn-gpuvm-off`: if present it writes
   `debug.phx_vcn_gpuvm=0` (default is already 0) and never enables it; otherwise after Stage 3
   acceptance it writes `debug.phx_vcn_gpuvm=1` only if the sysctl exists. Add the path to
   `tools/installer/nullarc_lib/model.py:KILL_SWITCHES` (`:131-141`) and the `docs/INSTALL.md`
   kill-switch table (`:98-107`).
2. Kernel gate is read on every dynamic create/BO/submit path (same pattern as `debug.phx_vcn_vt`
   in `vcnEnabled()`/`Device::gateOn()`); turning it off stops new dynamic operations immediately.
3. User-space environment opt-out (e.g. `PHXVCNVT_NO_GPUVMB=1`) in
   `phx_vcn_userclient_transport.cpp`/plugin for per-process fallback without sysctl.
4. On any dynamic failure, user-space never falls back to the legacy unfetchable `PHXN_VCN_F_GPUVM`
   path; it falls back to coherent (`PHXN_VCN_F_COHERENT_MC`) only on the "flag unknown / gate off"
   signals (`BadArgument`, `Unsupported` with no handle), and fails closed on `NoResources`/runtime
   errors, matching `testCoherentResourceFailureFailsClosed`
   (`tests/test_phx_vcn_userclient_transport.cpp:490-530`).

---

## 4. Proposed User-Space Migration (`libphxvcnvt` / `src/vcn/`)

### 4.1 Buffer partition: what stays fixed vs what becomes dynamic

Current decoder allocations (`src/vcn/phx_vcn_session.cpp:548-573`,
`src/vcn/phx_hevc_decoder.cpp:48-230`, `h264`/`vp9`/`av1` decoders analogous):

| Buffer | Size (4K Main10 example) | Current coherent placement | Dynamic mode |
|---|---:|---|---|
| Session context + codec hardware context | 128 KiB + 1.14 MiB (HEVC 10b refs=2; AV1 fixed 36.4 MiB) | arena | dynamic BO (RW) |
| Embedded messages/IT tables | 4 KiB (VP9 3.5 KiB, AV1 25 KiB) | arena | dynamic BO (RW) |
| Bitstream (floor 64 KiB, grows to AU size) | 64 KiB+ (potentially several MiB) | arena | dynamic BO (RW, reallocated on growth; optional keep in coherent slab if a hybrid is wanted) |
| IB (signature + decode IB, `kIbBufferBytes` 4 KiB) | 4 KiB | arena | dynamic BO (RW+EXEC) |
| DPB surfaces (`ensureDpbBuffer`, one per active slot) | 25,067,520 each | arena | dynamic BO (RW; large) |
| Target/output surfaces (`acquireTargetBuffer`, one per active slot/recycled) | 25,067,520 each | arena | dynamic BO (RW; large) |
| Encoder session/dpb/input/bitstream/feedback (`phx_vcn_enc_session.cpp:834-838`) | up to ~83 MiB at 4K Main10 | arena | dynamic BO (RW) through the same transport |

Recommendation: in dynamic mode make **every** `Transport::allocate` an independent BO (uniform,
no arbitrary size threshold); the small coherent arena is not needed by the new mode and remains
only as the fallback path. If a hybrid is desired for a minimal first bring-up, keep only IB +
session + embedded + bitstream in a small coherent slab (≤ 8 MiB) and move all DPB/target surfaces
and large codec hw contexts (AV1 36.4 MiB) to BOs; note that a 4K Main10/AV1 stream's hw context
itself is large enough that a uniform BO design is simpler and avoids a second allocation path.

### 4.2 Exact changes

1. `src/vcn/phx_vcn_userclient_transport.{h,cpp}`:
   - `UserClientConfig::flags`: accept `PHXN_VCN_F_GPUVM_BO` (and `F_ENCODE`); update `validConfig`
     known-flag/exclusivity checks (`:107-117`).
   - `UserClientOps`: add `queryGpuVmEnabled()` / `queryGpuVmPoolBytes()` best-effort IORegistry
     reads (like `queryCoherentPoolBytes`, `:221-239`); tests can override.
   - `PhxBringupVcnTransport::open` (`:279-403`):
     - When requested dynamic, attempt create with `config.flags`; if the response is flag-unknown
       (`BadArgument`/`Unsupported`, no handle) retry once with `PHXN_VCN_F_COHERENT_MC` (preserve
       `F_ENCODE`), never with legacy `F_GPUVM`; on `NoResources`/runtime error fail closed.
     - Verify `created.reserved & PHXN_VCN_CTX_F_GPUVM_BO`, `arena_va == 0`, `arena_bytes == 0`,
       `vmid == 0`; store mode `dynamicBo_ = true`, no arena cursor.
     - HELLO/QUERYINFO: optionally request `PHXN_HELLO_F_VCN_GPUVMB` in a second probe or tolerant
       query; older kernels reject unknown HELLO bits, so the mandatory HELLO keeps the existing
       request and dynamic capability is confirmed through create/QUERYINFO.
   - `LiveBuffer` gains `uint32_t vcnBoHandle` and `bool dynamic`; `allocate(size, alignment)`
     dynamic branch (`:488-518` is the coherent branch to parallel):
     - validate size/alignment; calloc CPU shadow; call selector 130 CREATE with
       `PHXN_VCN_BO_F_READ|WRITE` (plus `EXEC` for the IB from `ensureIbBuffer`, plus `NO_HIGH_UMA`
       only in tests); store kernel `va`, `bo_handle` as `Buffer.handle`, shadow in `Buffer.cpu`.
     - `release`: selector 130 FREE; if faulted/quarantined defer to `close()` (same rationale as
       `:581-603`).
     - `flushCpuWrites`/`readback`: for dynamic BOs, run the existing staging machinery
       (`ensureStaging`, `:712-764`) with selector 131 (`STAGING_TO_BO`/`BO_TO_STAGING`, chunked at
       `staging_.size` ≤ 32 MiB, alignment rules identical to `arenaBulk`); small writes may use
       the same path. `readback` copies staging -> Bo shadow.
     - `submit`: identical to current code (`in.ib_va = ib_.va`, selector 122); no `ibCovered`
       client check in kernel for dynamic mode.
   - `probeUserClientAbiWith`/`openRealTransport`: expose the new mode only when requested by config
     (existing callers default to coherent or legacy; no behavior change).
2. `src/vcn/phx_vcn_gpuvm_budget.h` (new pure header, mirrors kernel limits):
   - `gpuVmSurfaceBytes` (reuse `coherentSurfaceBytes`), `gpuVmHwContextBytes` (reuse
     `coherentHwContextBytes`), `gpuVmStreamBytes(codec,w,h,bitDepth,refs)` =
     session + hwctx + embedded + bitstream floor + IB + `(refs+2)*surface` + margin; returns 0 on
     invalid geometry; `gpuVmStreamFitsPool(bytes, poolBytes, connCap)`; `gpuVmDpbSlotsForStream`
     simply `refs` (or `refs+1`), no slot inflation; keep `coherentDpbSlotsForStream` unchanged for
     the fallback.
3. `src/vcn/phx_vcn_vt_backend.h` / `.mm`:
   - `RealTransportOpener` adds `virtual bool gpuVmBoAvailable() { return false; }` and
     `virtual uint64_t gpuVmPoolBytes() { return 0; }`.
   - `configureReal` (`:184-231`): if `opener_->gpuVmBoAvailable()` and not env-disabled, skip
     `coherentDpbSlotsForStream` refusal, validate with `gpuVmStreamFitsPool` (fail closed
     `-ENOMEM` if pool/limits cannot hold it), set `request.flags = PHXN_VCN_F_GPUVM_BO` (plus
     `F_ENCODE` when encoder), `request.dpbSlots = max(refs,1)`; otherwise keep the exact current
     coherent path. `coherentRefsFor` (`:122-129`) unchanged (HEVC SPS max refs, VP9/AV1 8).
   - `CvPixelBufferBackend::decodeRealInternal` calls `transport_.readback(target, ...)`; the
     dynamic transport performs BO -> staging -> shadow copy, so decoder code needs no change.
4. `src/nmplugin/phxvcnvt_decoder.mm:639-746` (`decoderStartSession`):
   - The preflight coherent planner check (`:665-677`) chooses dynamic planning when
     `state->realOpener->gpuVmBoAvailable()`: validate `gpuVmStreamFitsPool` instead of
     `coherentDpbSlotsForStream`; otherwise keep the coherent refusal (so software fallback stays
     clean). `VcnVtDecoderAbiAvailable` / registration unchanged.
5. `src/nmplugin/phxvcnvt_encoder.mm:380-420`:
   - Prefer `PHXN_VCN_F_GPUVM_BO | PHXN_VCN_F_ENCODE` when available (optional Stage 2; encoder
     4K currently fits 128 MiB, so this is a parity/multi-stream win, not the blocking ceiling).
6. `src/vcn/phx_vcn_session.cpp`, `phx_hevc_decoder.cpp`, `phx_h264_decoder.cpp`,
   `phx_vp9_decoder.cpp`, `phx_av1_decoder.cpp`, `phx_vcn_enc_session.cpp`:
   - **No functional changes required**: they already treat `Transport::Buffer.va` opaquely and call
     `readback` after decode. The session open (`phx_vcn_session.cpp:548-573`) allocates session and
     embedded buffers; `DecodeSession::submitCreate`/`decode` build the IB from `session_.va` and
     `embedded_.va`, so independent GPU VAs work as-is.
7. SPS DPB slot tightening (complementary win):
   - Dynamic mode removes the need to inflate `dpb_slots`; pass exact `refs` from the SPS/format
     description (`phxvcnvt_decoder.mm:280-281` HEVC `min(max(max_dec_pic_buffering_minus1+1,1),15)`,
     `:207` H.264 `maxNumRefFrames`, VP9/AV1 fixed 8 in `:323/:372/:424`).
   - In coherent fallback, keep `coherentDpbSlotsForStream` behavior; optionally move the pure
     codec hw-context/embedded sizing into a shared pure header (`core/vcn/vcn_gpuvm.h`) so the
     kernel `ctxArenaBytes` can charge the real fixed overhead instead of phantom frame slots
     (for 4K Main10 refs=2, slots=3 charge is 100,200,448 vs client 101,685,248: the current
     planner inflates to slots=4, 125,083,648, wasting ~23.4 MiB of the 128 MiB pool). This is a
     coherent-path optimization only and does not affect ABI.
   - Do not shrink the decoder's internal active slot count below the SPS-derived value
     (`HevcParser::kMaxDpbSlots=16`, `spsMaxDecPicBufferingMinus1`); the decoder's lazy per-slot
     target+DPB allocation (`HevcDecoder::ensureDpbBuffer`/`acquireTargetBuffer`,
     `phx_hevc_decoder.cpp:99-180`) already recycles inactive slots, so dynamic BOs only ever hold
     the real high-water (refs+2 surfaces).

---

## 5. Phased Execution Roadmap

### Stage 1 — Offline kernel MMHUB VMID & BO ABI (zero live impact)

**Files to modify/create**

- `src/phxbringup/PhxVcnABI.h`: additive flags/bits/constants, selectors 130/131 and the two
  structs (`phxn_vcn_bo` 64 B, `phxn_vcn_bo_io` 56 B).
- `src/phxbringup/core/vcn/vcn_vm.{h,cpp}` (new): `VcnVmTable` (root built from fence + optional
  coherent spans; dynamic `prepareRange`/`mapLocal`/`mapSys`/`unmap`; `phx::vm` PTE policy) and
  `VcnVaAllocator`; pure C++ over `os_iface`, no IOKit/STL.
- `src/phxbringup/core/vcn/vcn_gpuvm.h` (new): pure limits/validation/budget-planner helpers.
- `src/phxbringup/core/vcn/vcn_device.{h,cpp}`: `F_GPUVM_BO` mode, `Backend` new virtuals with
  fail-closed defaults, BO table/quotas/two-phase reserve/commit/abort/free, dynamic create/submit
  validation and packet placement, deferred drain/quarantine, `reprogramLive` inclusion.
- `src/phxbringup/v2/PhxBringupService.{h,cpp}`: `VcnHw` backing registry and new backend methods,
  `initVcnIdentity()` refactor, `physCopyRange` refactor from `arenaCopySys`, MMHUB ENG0
  invalidation helper, sysctl `debug.phx_vcn_gpuvm` (+ counters) in `registerVcnSysctls`, properties
  in `publishVcnProps`, teardown cleanup.
- `src/phxbringup/v2/PhxNativeClient.{h,cpp}`: selectors 130/131 dispatch and handlers,
  `doHello`/`doQueryInfo` capability bits, mode latch (coherent/dynamic/legacy), no-client-Space
  branch for dynamic, teardown ordering.
- `src/phxbringup/v2/PhxV2Tables.h`: selector parity rows/count (if adding 126/127/130/131 update
  the assert to 40; otherwise 38).
- Kernel tests: `tests/core/test_vcn_vm.cpp` (new: VA allocator overlap/reuse/overflow, 4-level
  walk/PTE bits for local and sys pages, map/unmap/rollback/fault injection, table budget, unmap
  flush visibility, static fence span, fault-injection leaks), extend `tests/core/test_vcn_device.cpp`
  (dynamic create/BO/quota/IB validation/packet shape/gate off/deferred free; coherent and legacy
  GPUVM regressions unchanged), `tests/core/test_vcn_abi.cpp`, `tests/core/test_v2_abi_parity.cpp`,
  `tests/core/test_vcn_ring.cpp` if ring packet names change. Add `test_vcn_vm` to
  `CORE_UNIT_TESTS` (`Makefile:1719-1728`); new kernel files are auto-discovered by
  `src/phxbringup/v2/build.sh` and `CORE_KERNEL_SRCS`/`CORE_TEST_DEPS` (`Makefile:1753-1755,1808-1810`).

**Host verification (offline only, `nice -n 15`)**

- `nice -n 15 make -j4 test-core` (ASan+UBSan; includes existing `test_vcn_*`, `test_gpuvm`,
  `test_bo_table`, `test_item74_*`).
- `nice -n 15 make test-core-tsan` (new `tsan_vcn_vm`/churn if added).
- `nice -n 15 make test-vcn` (ABI/coherent arena/transport unchanged).
- Optional offline kext compile/audit against the pinned SDK:
  `nice -n 15 sh src/phxbringup/v2/build.sh <MacKernelSDK>`,
  `nice -n 15 python3 -B tools/check_core_arch.py --audit-kext-bundle <out>/PhxBringup.kext --kernel-sdk <MacKernelSDK>`
  (must keep K1 frame ≤1024 B, K2 no C++/STL runtime, K5 imports exported, `phx-build` 36).

**Acceptance criteria for Stage 1**

- Existing `test-core` (37 tests) and `test-vcn` remain green; coherent and legacy GPUVM tests pass
  byte-for-byte unchanged.
- New dynamic unit tests prove: BO mapping VA uniqueness, PTE encode (kLocalRw / kSysPage, no VA
  aliasing), rollback on partial map, quota/bounds rejections, IB-ownership validation, gate-off
  refusal, packet shape `INDIRECT_BUFFER(vmid 8..15, BO VA)+FENCE(fence VA)+TRAP+END` with no
  register packets, and deferred free safety.
- `kKextBuild == 36`; `src/phxbringup/PhxBringup.cpp` untouched; no live system touched.

### Stage 2 — User-space `libphxvcnvt` Dynamic DPB BOs + Offline 4K Main10 Planner/Tests

**Files to modify/create**

- `src/vcn/phx_vcn_gpuvm_budget.h` (new): dynamic budget/limits/planner pure header, mirroring
  kernel constants; `gpuVmStreamBytes`/`gpuVmStreamFitsPool`, `gpuVmDpbSlotsForStream`.
- `src/vcn/phx_vcn_userclient_transport.{h,cpp}`: dynamic mode config/open/fallback, `LiveBuffer`
  BO fields, selector 130 create/free/query, selector 131 upload/readback with staging BO,
  IB file-executable flag, capability/pool property queries, error mapping, quarantine behavior.
- `src/vcn/phx_vcn_vt_backend.{h,mm}` and `src/nmplugin/phxvcnvt_decoder.mm`: dynamic-aware planning
  and opener capability; keep coherent fallback; `phxvcnvt_encoder.mm` optional dynamic migration.
- Tests:
  - `tests/test_phx_vcn_gpuvm.cpp` (new): planner arithmetic for 4K Main10 refs 2/3/4/6/8, 4K
    VP9/AV1, multi-stream, pool/limits, overflow/refusal.
  - `tests/phx_vcn_fake_kernel.h` + `tests/test_phx_vcn_userclient_transport.cpp`: emulate
    selectors 130/131 + capability flags/properties; cover dynamic create/allocate/flush/readback/
    submit/release, 25,067,520-byte BO round-trip, staging growth up to 32 MiB, fallback to
    coherent only on unknown-flag/gate-off, fail-closed on `NoResources`, assert no legacy
    `PHXN_VCN_F_GPUVM` retry after dynamic resource failure, quarantine on fault.
  - `tests/test_phx_vcn_coherent_arena.cpp` (extend): coherent boundaries unchanged; dynamic budget
    proves 4K Main10 refs=3/4/8 fit target pool (~150-255 MiB) while coherent still refuses them.
  - `tests/test_phx_vcn_vt_session.mm`, `tests/test_phx_vcn_vt_real_pipeline.mm`,
    `tests/test_phx_vcn_vt_enc_session.mm`: injected opener advertises dynamic; verify
    `decoderStartSession`/`configureReal` choose dynamic for 4K Main10 and fall back coherent when
    opener reports unavailable; mock paths unchanged.
- Build targets: `make test-vcn`, `make test-vt`, `make test-core`; update `VCN_TESTS`/Makefile
  dependencies as needed.

**Acceptance criteria for Stage 2**

- All offline tests green under ASan/UBSan; 4K Main10 dyn budget test passes; coherent fallback
  tests unchanged; `build/libphxvcnvt.dylib` and `-san` build clean with `-Wall -Wextra -Werror`.
- No live kernel/plugin install, no GPU submission.

### Stage 3 — Controlled Live 780M Verification

**Preconditions (owner approval required; no auto-deploy)**

- Explicit owner approval for a hardware candidate; AGENTS hardware safety gate applies. Never mutate
  live EFI, AuxKC, NVRAM, SIP/AMFI, WindowServer, or `NVMTLDriver.bundle` in place.
- Record read-only baseline: `kextstat`, `ioreg -rn PhxBringup` (`phx-build == 36`,
  `phx-vcn-arena-pool-bytes`, `phx-vcn-arena-backing`), `sysctl debug.phx_vcn_*`, Node fault counters,
  WindowServer PID, and staged build hashes/UUIDs (release record only; keep private data out of git).
- Backups: current kext/plugin/AuxKC/NMTrustList images and hashes; rollback scripts tested offline.
- Offline pre-checks: Stage 1+2 tests green; kext bundle audit
  (`tools/check_core_arch.py --audit-kext-bundle`); ad-hoc sign and
  `codesign --verify --deep --strict`; `boot_args_sha256` / startup `expected_build=36` contract
  unchanged; never bump `kKextBuild`.

**Staged install (owner-run/maintainer)**

1. Build staged kext with `src/phxbringup/v2/build.sh <MacKernelSDK>`; audit; stage outside live
   paths. Prepare dylib `build/libphxvcnvt.dylib` and verify its ABI/CDHash expectations.
2. Deploy the staged plugin atomically (stage, sign, validate, `renamex_np(..., RENAME_SWAP)`, never
   overwrite live in place); regenerate `NMTrustList.kext` via
   `tools/security/gen-cdhash-manifest.py --emit-trust-list-kext` and rebuild AuxKC preserving all
   existing AuxKC kexts according to the repository procedure. Keep backups and rollback artifacts.
3. Reboot/reload only as authorized; verify `phx-build = 36`, all baseline kexts/NMTrust counters,
   `phx-vcn-arena-pool-bytes` unchanged, and `debug.phx_vcn_gpuvm` present and **0** by default.

**Verification ladder (one variable at a time, `nice -n 15`, Wave32 interlock preserved:
`NVMTL_COMPUTE_WAVE_SIZE=32`, `RADV_PERFTEST` containing `cswave32`, scoped `NVMTL_ALLOW_NN`)**

1. **Control run (gate 0)**: run the existing live 1080p H.264/HEVC decode probe / `vcn_media_probe`
   on the coherent path; confirm identical behavior, `phx-vcn-gpuvm = 0`, `errors/resets` unchanged,
   WindowServer PID unchanged. This is the live control.
2. **Enable dynamic**: `sysctl -w debug.phx_vcn_gpuvm=1` (no reboot); verify IORegistry
   `phx-vcn-gpuvm=1`, `phx-vcn-gpuvm-pool-bytes`, `debug.phx_vcn_gpuvm_bos/bytes`.
3. **Small geometry smoke**: 320x240 / 720p H.264 or HEVC decode through the plugin; verify
   `debug.phx_vcn_decodes` increments, `debug.phx_vcn_errors`, `debug.phx_vcn_resets`, MMHUB/display
   fault counters do not change, decoded bytes match software reference (bit-exact for known small
   streams). If wedge/timeout: `sysctl -w debug.phx_vcn_gpuvm=0`, stop, capture diagnostics
   (`debug.phx_vcn_last_step`, `phx-vcn-last-step`, `logTimeoutDiag` MMHUB fault regs, kernel log),
   roll back.
4. **4K HEVC Main10 P010**: decode a known 4K Main10 fixture (refs ≥ 4, e.g. 4-8) with
   `tools/vcn/vcn_media_probe --live` / supplied input; verify preflight now succeeds (was refused at
   `decoderStartSession`), frames/errors/pixel format (`0x78343230` P010) and luma mean/hash match
   software decode, `debug.phx_vcn_decodes` increases by frame count, `phx-vcn-gpuvm-*` shows ~150-
   255 MiB allocated, `debug.phx_vcn_errors == 0`, `resets == 0`, no fault counters change.
5. **Stress / multi-stream**: loop a B-frame/Main10 stream through several GOPs (DPB slot recycling),
   then two concurrent dynamic contexts (two 4K Main10 streams or 4K Main10 + 1080p) to exercise
   multiple VCN VMIDs on the shared table; verify retirement/release returns all BOs and
   `phx-vcn-gpuvm-bytes` returns to 0; optional wake/sleep cycle to confirm power-down/DPG and
   `reprogramLive` still work.
6. **UU 远程 live test**: an authorized remote session (UU remote) attaches to the 780M host and runs
   the same probe/counters/rollback script; record sanitized results (counters, hashes, pass/fail,
   no raw machine dumps) in the release record. Any anomaly aborts the trial.

**Stage 3 rollback**

- Immediate software rollback: `sysctl -w debug.phx_vcn_gpuvm=0` (or touch
  `/Users/Shared/gpu/phxvcn-gpuvm-off` and let launchd write 0), which makes user-space fall back
  to the coherent path on the next session (no reboot required for the kill-switch alone).
- Binary rollback: restore backed-up staged kext/plugin/AuxKC/NMTrustList via the documented
  staged procedure (atomic swap + manifest regeneration), verify hashes/UUIDs, `phx-build = 36`,
  reboot if required by the kext procedure. Kill switch and rollback are tested before any live
  dynamic run. Never touch EFI/NVRAM/SIP/AMFI.

---

## 6. Risk Matrix & Rollback Strategy

| Risk | Likelihood | Impact | Mitigation / detection | Rollback |
|---|---|---|---|---|
| MMHUB page fault / VCN fetch hang due to missing mapping (e.g. fence page, IB VA or BO VA not in table) | Medium (new path) | High (context wedge, possible system stall) | Single root table explicitly maps fence at `fbMcBase+fenceOff_`, coherent pool (if any), and every BO before submit; kernel validates IB range ownership/EXEC; PTEs kLocalRw/kSysPage match proven encoder; `logTimeoutDiag` logs `MM_HUB` fault status/addr (`:2784-2800`); default `debug.phx_vcn_auto_recover=0` faults context without power-cycling; never submit with failed map/invalidate; offline fault-injection tests | `debug.phx_vcn_gpuvm=0` -> coherent path; `debug.phx_vcn_auto_recover` stays 0; staged binary restore + reboot; quarantine DMA-live bo backings (never free) |
| Stale TLB after dynamic map/unmap/VA reuse | Medium | Medium/High (wrong page or fault) | Flush PDE/PTE lines + `mfence`; ENG0 invalidate all active VCN VMIDs serialized with `programVmid` under Device lock; no unmap while in-flight (drain/quarantine); fresh VA allocator + invalidation before reuse; host tests assert order/visibility | stop dynamic ops; fault context; restart session; revert to coherent |
| MMHUB global/ENG16 collateral (display zero-copy) | Low if invariants held | Critical (hard reset / display corruption) | Never write MMHUB-global `L2_CNTL`/aperture/AGP registers (Stage 5F hard reset); never touch ENG16 `0x1A761/773/785`; reuse only `programMmhubVmid`/ENG0 per-VMID sequence; code review/grep tests | Reboot from separate machine after staged rollback; restore prior kext; keep display zero-copy paths untouched |
| DPG power interaction regression | Low | High (immediate SoC reset on Phoenix as seen historically) | Do not change `powerUp`/`dpgBoot`/`powerDown`/`dpgStop`; keep `FW_QUEUE_DPG_HOLD_OFF` in byte 1 (`2u<<8`), `dpgStop` clears only `0x4` preserving `0x101`, no non-DPG RMW under DPG; dynamic BO map/unmap runs while powered/idle; `reprogramLive` re-programs the same root after power-up | `debug.phx_vcn_gpuvm=0`; if wedge, stop VCN contexts (release) and follow existing `powerDown`; restore prior kext via staged rollback |
| Shared-root isolation: one connection's malformed IB addresses another VCN BO's VA | Low/Medium (trusted plugin; same exposure class as current shared coherent arena) | Medium | Kernel assigns unique VAs and exposes only owner's BO VA; validates IB handle ownership/EXEC/bounds; per-connection quotas; cap BO sizes; no kernel/physical addresses returned; document hardening path (per-context table + exclusive VMID) for later | Disable dynamic mode; coherent fallback; security review before enabling by default |
| Memory pressure / OOM / fragmentation in high-UMA pool or table budget | Medium | Medium | Per-BO/ctx/conn caps; `UmaPool` allocation/quarantine semantics; `prepareRange` exact table reservation with bounded `kMaxTables`; fail closed `NoResources`, never fall back legacy GPUVM; Sys-pages fallback only when explicitly allowed/available; tests force allocation failures and rollback | Fault returns error; VT/software fallback; disable mode via kill switch |
| Lock-order / blocking-under-mutex violation in kext | Medium if implemented carelessly | High (sim abort / kernel deadlock) | Follow `os_iface.h` DAG: no `phx_os_mem_alloc`/`mem_free`/`sleep` under any mutex; two-phase prepare/map outside locks, Device-lock commit only for bookkeeping + bounded MMHUB invalidation; BoTable lock never nested with Device lock (selector 131 pins like 127); `tsan`/sim strict lock-order tests and `check_core_arch.py` gate | Fix offline; staged rollback |
| ABI/capability break with older kernels or clients | Low | Medium | Additive flags/selectors only; old tests unchanged; fallback only on flag-unknown/gate-off; new struct sizes static_asserted; selector parity tests; `kKextBuild=36`; existing HELLO request unchanged | Revert user-space/dylib; keep coherent path |
| AuxKC / NMTrustList / startup contract mismatch | Low (if staged procedure followed) | High (boot/startup refusal) | Keep `kKextBuild=36`; staged ad-hoc sign + `codesign --verify --deep --strict`; regenerate trust list via `gen-cdhash-manifest.py --emit-trust-list-kext`; rebuild AuxKC preserving all kexts; verify startup `expected_build=36` and `boot_args_sha256` untouched; no live in-place overwrite | Restore backed-up kext/AuxKC/NMTrustList + reboot; keep rollback artifacts |
| Performance: per-BO copy / zeroing overhead at 4K | Medium | Low/Medium | High-UMA `UmaPool::alloc` zeroes once per BO lifetime; DPB slots allocated once and reused; selector 131 moves up to 32 MiB per call; short-lived WB alias copy; future optimization (WB alias direct map / zero-skip for frame surfaces) out of scope | Disable dynamic mode; coherent path remains baseline |

### Rollback summary (exact)

1. **Runtime kill switch (no reboot, no file changes)**: `sysctl -w debug.phx_vcn_gpuvm=0`; new
   dynamic creates/BOs/submits return `Unsupported`/fail closed, and user-space falls back to the
   coherent path for the next session. LaunchD equivalent: touch
   `/Users/Shared/gpu/phxvcn-gpuvm-off` (script writes 0 when it starts; for immediate effect also run
   the sysctl).
2. **User-space revert**: restore previous signed `libphxvcnvt.dylib` atomically (stage + swap +
   NMTrustList/AuxKC update if CDHash allow-list includes it) and restart the affected process/daemon.
3. **Kernel revert**: restore prior staged `PhxBringup.kext` (same build 36 identity, prior binary
   hash) through the staged install procedure with NMTrustList regeneration, then reboot; verify
   baseline properties/sysctls/kextstat and keep the backup artifacts intact.
4. **No destructive cleanup**: never delete rollback backups or touch EFI/NVRAM/SIP/AMFI; any
   quarantined DMA-live backing is tracked to teardown-until-reboot, matching existing UMA/BO
   quarantine policy.

---

## 7. Open Decisions for Owner Review Before Stage 1

Owner approved all Section 7 defaults for Stage 1 implementation on 2026-12-18:
1. Single shared kernel VCN page-table root + existing MMHUB VMIDs `8..15` + ENG0 TLB invalidation
   (no MMHUB globals / ENG16).
2. Quota defaults `PHXN_VCN_MAX_BO_BYTES = 512 MiB`, per-context `1 GiB`, per-connection `2 GiB`,
   high-UMA-primary / Sys-pages-fallback.
3. Kill-switch naming `debug.phx_vcn_gpuvm` (default `0` through Stage 1-2; explicit approval only
   in Stage 3), `/Users/Shared/gpu/phxvcn-gpuvm-off`, and user-space env opt-out (Stage 2).
4. Encoder stays on the coherent arena until Stage 3 decode acceptance completes.

---

## 8. Stage 1 Implementation Status & Offline Verification (2026-12-18)

Implemented on `AgnoyZ/vcn-gpuvm-design` (zero live system edits, no installed kext/dylib, no GPU
submission; `kKextBuild` remains `36`):

- **Additive ABI** — `src/phxbringup/PhxVcnABI.h`: `PHXN_SEL_VCN_BO = 130`,
  `PHXN_SEL_VCN_BO_IO = 131`; `phxn_vcn_bo` (64 B) and `phxn_vcn_bo_io` (56 B);
  `PHXN_VCN_F_GPUVM_BO (1<<4)`, `PHXN_VCN_CTX_F_GPUVM_BO (1<<1)`,
  `PHXN_HELLO_F_VCN_GPUVMB (1<<12)`, `PHXN_INFO_VCN_GPUVMB (1<<10)`; BO op/flags,
  `PHXN_VCN_MAX_BO_BYTES/CTX_CAP/CONN_CAP/BO_IO_MAX`, `PHXN_VCN_MAX_TOTAL_BO = 256`,
  `PHXN_VCN_MAX_BO_PER_CONN = 128`. Selectors 120..127 and their structs are unchanged.
- **Shared mutable VCN page table** — `src/phxbringup/core/vcn/vcn_coherent_pt.{h,cpp}`:
  `CoherentPageTable` (aliased `VcnVmTable` in `vcn_vm.h`) gained `init()`, `mapLocal()`,
  `mapMem()`, `unmap()` and a 3072-table budget; static `build()`/fence/coherent spans remain
  byte-compatible. `src/phxbringup/core/vcn/vcn_vm.{h,cpp}` adds `VcnVaAllocator` over
  `0x0000010000000000..+64 GiB` (fixed 256 allocations, 4 KiB..2 MiB alignment, first-fit reuse).
- **Device/shell dynamic mode** — `src/phxbringup/core/vcn/vcn_device.{h,cpp}` adds the dynamic
  `Ctx` mode, fail-closed `gpuVmGate`, Device BO table (`Bo`, two-phase reserve -> backend map ->
  commit/invalidate), selector 130 create/query/free with 512 MiB/BO + 1 GiB/context + 2 GiB/conn
  quotas, selector 131 `boCopy`, BO-owned EXEC IB validation, the no-prefix
  `INDIRECT_BUFFER(vmid, VA)+FENCE+TRAP+END` packet, and safe unmap/invalidate/free plus
  DMA-live quarantine on in-flight/faulted release/clientClose/destroy. New `Backend` virtuals
  default fail-closed (`gpuVmMap/UnmapPt/FreeBacking/Copy/Invalidate/vcnVmRoot`).
- **Shell (`VcnHw`) and UserClient** — `src/phxbringup/v2/PhxBringupService.{h,cpp}` implements
  the backend with high-UMA primary / `PHX_OS_MEM_SYS_PAGES` fallback, VA/table map, a gate
  (mutex+condition only around the flag, never over allocations), `physCopyRange` (same WB/WC
  4 MiB chunk + cache-maintenance path as `arenaCopySys`), MMHUB ENG0-only `gpuVmInvalidate`
  (per-VMID sem/req/ack, never MMHUB globals or ENG16), `registerVcnGpuVmSysctls()` with
  `debug.phx_vcn_gpuvm` (INT RW, default `0`) + `phx_vcn_gpuvm_bos/bytes/faults` (RD), and
  `phx-vcn-gpuvm*` IORegistry properties. `initCoherentIdentity()` still builds the shared root
  with the fence span when no coherent pool candidate is available, while keeping the coherent
  refusal latched. `src/phxbringup/v2/PhxNativeClient.{h,cpp}` wires selectors 130/131, HELLO/INFO
  capability bits, the coherent/dynamic mode latch, and skips client Space setup/prepare for
  dynamic contexts. `PhxV2Tables.h` selector table now has 40 entries (adds 126/127/130/131).
- **Kill-switch & docs** — `tools/launchd/phx-vcn.sh` honors `/Users/Shared/gpu/phxvcn-gpuvm-off`
  and `PHX_VCN_GPUVMB` (default `0`, only writes the sysctl when the kernel advertises it);
  `/Users/Shared/gpu/phxvcn-gpuvm-off` added to `tools/installer/nullarc_lib/model.py`,
  `docs/INSTALL.md`, `tools/installer/README.md`.

**Offline verification (all commands run with `nice -n 15`; no live system touched):**

- `make -j2 test-core`: **OK — 39 tests, ASan + UBSan** (includes new `test_vcn_vm`,
  `test_vcn_gpuvm`, and all existing VCN/ABI/security/gpuvm suites).
- `make -j2 test-core-tsan`: **OK — 7 tests, ThreadSanitizer, 0 races**.
- `make -j2 test-vcn`: **OK** (all VCN host suites including `test_phx_vcn_abi`,
  `test_phx_vcn_userclient_transport`, coherent arena refusal table unchanged).
- `env -u NVMTL_VCN_VT -u NVMTL_VCNVT -u NMXVT -u PHXVCNVT_REAL make -j2 test-vt`: **OK**
  (backend, registration, session, real pipeline, encoder session; test-only gate env unset).
- `make -j2 build/libphxvcnvt.dylib build/libphxvcnvt-san.dylib`: built cleanly offline.
- Offline kext build `sh src/phxbringup/v2/build.sh <MacKernelSDK>`: **OK** (ad-hoc signed,
  `codesign --verify --deep --strict` passes); `python3 -B tools/check_core_arch.py
  --audit-kext-bundle src/phxbringup/build/v2-private/PhxBringup.kext --kernel-sdk <MacKernelSDK>`:
  **audit-kext-bundle: OK** — K1 largest frame 904 B (< 1024), K2 no C++/STL runtime, K3 3-file
  bundle/signature, K4 cache-maint/MTYPE checks, K5 395 imports all exported by the live KC.
- `python3 -B tests/test_nullarc_installer.py` (9 tests) and `tests/test_installer_v040.py`
  (8 tests): **OK**.

New tests cover: mutable map/unmap/remap and overlap refusal; PTE/PDE policy and scatter-gather
SYS pages; rollback on chunk-allocation failure; VA allocator alignment/overlap/reuse/full-table;
`debug.phx_vcn_gpuvm == 0` fail-closed create/BO/copy with coherent fallback still working;
selector-130 validation (ABI/op/reserved/size/alignment/handle), selector-131 bounds/OOB/alignment;
BO quota boundaries (512 MiB, 1 GiB/context, 2 GiB/connection); map/invalidate failure rollback;
`unmap -> invalidate -> free` ordering; BO-EXEC IB ownership/range validation and packet shape;
DMA-live quarantine on in-flight/faulted release and Device destroy; and shell source contracts
for ENG0-only invalidation and selector wiring.

Not yet done at Stage 1 close: Stage 2 user-space transport/planner migration and host tests
(implemented in Stage 2, §9); Stage 3 controlled live 780M verification (explicit owner approval
required).

---

## 9. Stage 2 Implementation Status & Offline Verification (2026-12-18)

Implemented on branch `AgnoyZ/vcn-gpuvm-stage2` (based on `origin/main` `85f11bf`; zero live system
edits, no installed kext/dylib, no GPU submission; `kKextBuild` untouched):

- **Pure dynamic planner** — new `src/vcn/phx_vcn_gpuvm_budget.h`: reuses the coherent codec/surface
  arithmetic and adds `gpuVmStreamBytes`, `gpuVmStreamFitsPool`, `gpuVmDpbSlotsForStream` (exact SPS
  reference count, no slot inflation), `gpuVmEffectivePool`, `gpuVmStreamsForConnection` against the
  kernel quotas (512 MiB/BO, 1 GiB/context, 2 GiB/connection) and the live
  `phx-vcn-gpuvm-pool-bytes` budget. `coherentDpbSlotsForStream` is unchanged.
- **Transport** — `src/vcn/phx_vcn_userclient_transport.{h,cpp}`:
  - `UserClientOps::queryGpuVmPoolBytes()` (IORegistry `phx-vcn-gpuvm-pool-bytes`);
    `gpuVmModeEnvAllowed()` (`NVMTL_VCN_GPUVM=0` or `PHXVCNVT_NO_GPUVMB=1` opts out);
    `probeUserClientGpuVmBo[With]()` (HELLO + QUERYINFO `PHXN_*_VCN_GPUVMB`, no context).
  - `open()` sends the additive second HELLO requesting `PHXN_HELLO_F_VCN_GPUVMB`, requires
    `PHXN_INFO_VCN_GPUVMB`, and prefers dynamic mode for decode contexts (or an explicit
    `PHXN_VCN_F_GPUVM_BO` request). Fallbacks: dynamic -> coherent on flag-unknown only;
    coherent -> legacy GPUVM for decode only as before; explicit legacy GPUVM is honoured unchanged;
    `NoResources`/runtime failures fail closed with no retry in another mode. Encoder
    (`F_ENCODE`) contexts always stay coherent. The transport verifies
    `PHXN_VCN_CTX_F_GPUVM_BO`, zero arena and vmid 0.
  - `allocate()` dynamic branch creates each buffer with selector 130 (`PHXN_VCN_BO_F_READ|WRITE`,
    `EXEC` for the IB), keeps a zeroed CPU shadow and the kernel VA. `flushCpuWrites`/`readback`
    use selector 131 through the existing reusable Sys staging BO (4 MiB growing to <= 32 MiB,
    4-byte head rounding, chunking); failures fault and quarantine with no selector-126 fallback.
    `release`/`close` free via selector 130 (deferred while faulted/quarantined).
- **VT backend/plugin** — `src/vcn/phx_vcn_vt_backend.h/.mm`: `RealTransportOpener` gains
  `gpuVmBoAvailable()`/`gpuVmPoolBytes()`; `configureReal` plans dynamic (exact `dpb_slots`, dynamic
  flags) when available and otherwise keeps the Stage 10A coherent path byte-for-byte.
  `src/nmplugin/phxvcnvt_decoder.mm` production opener implements both; `decoderStartSession`
  preflights with `gpuVmDpbSlotsForStream` in dynamic mode so 4K HEVC Main10 refs=3..8 and 4K
  VP9/AV1 reach the decoder instead of being refused at 128 MiB. The encoder is unchanged.
- **Tests** — new `tests/test_phx_vcn_gpuvm.cpp` (planner arithmetic/boundaries);
  `tests/phx_vcn_fake_kernel.h` models dynamic capability, selector 130/131, quotas and failure
  modes; `tests/test_phx_vcn_userclient_transport.cpp` adds dynamic lifecycle, 4K Main10 P010
  surface round-trip, fallbacks/env opt-out/fail-closed, and I/O failure tests;
  `tests/test_phx_vcn_vt_real_pipeline.mm` adds a real-VT dynamic HEVC Main10 pipeline and dynamic
  vs coherent 4K Main10/AV1 preflight tests. `VCN_TESTS` and the VT/dylib dependency lists include
  the new files.

**Offline verification (all `nice -n 15`, `-j2`; no live system touched):**

- `make -j2 test-vcn`: **OK** (all VCN host suites, including `test_phx_vcn_gpuvm`,
  `test_phx_vcn_userclient_transport`, `test_phx_vcn_coherent_arena`, `test_phx_vcn_abi`).
- `env -u NVMTL_VCN_VT -u NVMTL_VCNVT -u NMXVT -u PHXVCNVT_REAL make -j2 test-vt`: **OK**
  (backend, registration, session, real pipeline including the new dynamic tests, encoder session).
- `make -j2 test-core`: **OK — 39 tests, ASan + UBSan** (kernel core unchanged by Stage 2).
- `make -j2 build/libphxvcnvt.dylib build/libphxvcnvt-san.dylib`: built cleanly offline with
  `-Wall -Wextra -Werror` (not installed or signed into any live path).

Key evidence: 4K HEVC Main10 P010 dynamic acceptance refs=2..8 (101,685,248 .. 255,223,808 B) with
coherent 128 MiB still refusing refs>=3; 4K VP9/AV1 8/10-bit refs=8 accepted dynamically and refused
coherently; dynamic BO lifecycle (create/EXEC IB/selector-131 upload+readback/free) and fallback
paths all pass under ASan/UBSan.

Not yet done: Stage 3 controlled live 780M verification (explicit owner approval required).

---

## 10. Stage 3C-2 Root-Cause Fix (MC-Identity VA + Timeout Latch + Encoder Token Contract)

### 10.1 Verified Hardware Root Cause (`SYSTEM_ACCESS_MODE=0`)

During Stage 3C-2 live read-only MMHUB 3.0.1 hardware inspection on Radeon 780M (`kKextBuild = 36`,
Stage 5F baseline with zero MMHUB-global register writes), every dynamic GPUVM decode session stalled
on its very first `MSG_CREATE` IB (`lastStep = 30`, `debug.phx_vcn_errors` incremented, zero MMHUB
protection faults):

| MMHUB 3.0.1 Register (Seg 1 `0x1A000`) | Observed Live Value | Effect |
|---|---:|---|
| `MMMC_VM_FB_LOCATION_BASE` (`0x1A8EC`) | `0x00008000` | FB MC base = `0x0080_0000_0000` (512 GiB) |
| `MMMC_VM_FB_LOCATION_TOP` (`0x1A8ED`) | `0x000080FF` | FB MC top = `0x0080_FFFF_FFFF` (516 GiB, 4 GiB FB) |
| `MMMC_VM_SYSTEM_APERTURE_LOW_ADDR` (`0x1A8F1`) | `0x00200000` | Low = `0x0080_0000_0000` (512 GiB) |
| `MMMC_VM_SYSTEM_APERTURE_HIGH_ADDR` (`0x1A8F2`) | `0x0800003F` | High = `0x2000_00FF_FFFF` (~32 TiB) |
| `MMMC_VM_MX_L1_TLB_CNTL` (`0x1A8F3`) | `0x00000501` | `ENABLE_L1_TLB=1`, `SYSTEM_ACCESS_MODE=0` (`PHYSICAL_ACCESS_ONLY`) |
| `MMVM_L2_CNTL` (`0x1A700`) | `0x00080602` | `ENABLE_L2_CACHE=0` (UEFI default) |
| `MMVM_L2_PROTECTION_FAULT_STATUS` (`0x1A70C`) | `0x00000000` | Zero faults (UTCL1 bypassed page walk) |

Because `SYSTEM_ACCESS_MODE = 0` bypasses GPUVM page-table translation for all addresses inside
`[SYSTEM_APERTURE_LOW, SYSTEM_APERTURE_HIGH]` (`[512 GiB, 32 TiB]`):

- **Coherent mode** (`fbMcBase + off` in `[0x80_0C60_0000, 0x80_19A0_0000)`) succeeded because those
  addresses are real framebuffer MC addresses inside `[512 GiB, 516 GiB)`, so bypassing VMID 8's page
  table still landed on the exact backing VRAM bytes.
- **Stage 1 dynamic BOs** assigned VAs at `kVcnGpuVmVaBase = 0x0000_0100_0000_0000` (1 TiB), which
  fell inside `[512 GiB, 32 TiB]` yet outside `[512 GiB, 516 GiB)`. MMHUB bypassed VMID 8's 4-level
  page table and routed the `MSG_CREATE` IB fetch untranslated to default/unmapped memory (`0x0`),
  stalling VCN without raising an MMHUB fault.

### 10.2 Option 1 Fix (Zero MMHUB-Global Writes, `kKextBuild = 36`)

1. **MC-Identity VA for High-UMA Dynamic BOs (`core/vcn/vcn_vm.{h,cpp}`, `v2/PhxBringupService.{h,cpp}`):**
   - `VcnHw::gpuVmMap()` validates and assigns **`va = a.mcBase = fbMcBase_ + a.vramOffset`** via
     `phx::vcn::resolveHighUmaMcIdentityVa()` inside the hardware-proven high-UMA FB MC aperture
     (`[0x80_1000_0000, 0x80_FC00_0000)`, ~3.7 GiB), and maps `coherentPt_.mapLocal(va, a.physBase, bytes)`
     into the shared 4-level page table.
   - Non-high-UMA / `PHXN_VCN_BO_F_NO_HIGH_UMA` (`SYS_PAGES`) fallback fails closed with
     `Status::NoMemory` so no untranslated VA outside the FB MC aperture is ever emitted.
   - `VcnHw::gpuVmUnmapPt()` / `gpuVmFreeBacking()` cleanly unmap `b->va` and free `b->uma` while
     preserving DMA-live quarantine (no `vaAlloc_` record needed because `UmaPool` enforces disjoint
     `[vramOffset, vramOffset + bytes)` ranges and retains quarantined ranges).
   - Preserves `kKextBuild = 36`, `debug.phx_vcn_gpuvm` default `0`, and **zero** writes to
     MMHUB-global registers or ENG16.
2. **Timeout Diagnostic Latch (`core/vcn/vcn_vm.{h,cpp}`, `v2/PhxBringupService.{h,cpp}`):**
   - `VcnHw::logTimeoutDiag(uint32_t seq)` latches the captured timeout snapshot into
     `phx::vcn::TimeoutDiagLatch` (lock-free atomics) alongside `IOLog(...)`.
   - `PhxBringup::publishVcnProps()` exports durable IORegistry properties:
     `phx-vcn-timeout-seq`, `phx-vcn-timeout-rptr`, `phx-vcn-timeout-wptr`,
     `phx-vcn-timeout-status`, `phx-vcn-timeout-vcpu`, `phx-vcn-timeout-pwr`,
     `phx-vcn-timeout-mmhub-fault`, and `phx-vcn-timeout-mmhub-addr`.
3. **Userspace Encoder VT Frame-Token Contract Fix (`src/nmplugin/phxvcnvt_encoder.mm`):**
   - In `encEncodeFrame()`, every error path that calls
     `VTEncoderSessionEmitEncodedFrame(s->vtSession, frame, errStatus, 0, nullptr)` now returns
     `noErr`, matching the earlier validation branches and eliminating VideoToolbox's double-claim
     `Unrecognised VTVideoEncoderFrame token` warnings on encoder failures.

### 10.3 Offline Verification Scope

All changes are verified offline only (no live EFI, AuxKC, NVRAM, runtime sysctl, or GPU/VCN
submissions):

- `test_vcn_vm`: MC-identity VA resolution (`va == fbMcBase + vramOffset`), disjoint high-UMA
  allocations, remap/reuse, quarantine preservation, non-MC/OOB/alignment refusals, and
  `TimeoutDiagLatch` record/snapshot/reset tests.
- `test_vcn_gpuvm`: high-UMA MC-identity VA range checks, fail-closed `PHXN_VCN_BO_F_NO_HIGH_UMA`
  refusal (`Status::NoMemory`), `lastStep=30` timeout latch test, and shell source-contract checks
  (zero MMHUB-global/ENG16 writes, `resolveHighUmaMcIdentityVa`, `phx-vcn-timeout-*` publication).
- `test_vcn_stage5a`: unchanged zero MMHUB-global / ENG16 / safe-DPG source-contract gate.
- `test_phx_vcn_userclient_transport`: updated dynamic BO fake-kernel VA range to FB MC aperture.
- `test_phx_vcn_vt_enc_session`: added `runEncoderErrorPathTokenContract()` verifying both
  session-open failure and per-frame submit failure return `noErr` from `VTCompressionSessionEncodeFrame`
  while delivering `kVTVideoEncoderMalfunctionErr` exactly once per frame via the output callback.
- Offline `PhxBringup.kext` build + K1–K5 audit (`kKextBuild == 36`) and offline
  `libphxvcnvt.dylib` / `libphxvcnvt-san.dylib` builds.
