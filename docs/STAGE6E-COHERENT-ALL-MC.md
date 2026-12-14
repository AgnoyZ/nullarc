# Stage 6E — coherent all-MC VCN submit path

Status: **offline candidate only** (branch `AgnoyZ/item36-m2-vcn-kernel`). Nothing here was run on
hardware, installed, staged into EFI, or loaded.

## Problem

Stage 6A (`363d9d5`) translated only the `INDIRECT_BUFFER` operand of a GPUVM submission from the client
VA to the IB buffer's physical/MC address. VCN 4.0.2's VCPU fetches the IB untranslated, but the pointers
*inside* that IB still named GPU VAs. That is a configuration which has never decoded: the proven
`vcndecode --live` path runs with `vmid = 0` and every pointer (IB, message, bitstream, DPB, output) at
`fbMcBase + vramOffset`. Stage 6E removes the mixed shape and adds that coherent shape to the non-root ABI.

The same change also fixes a latent lock-discipline defect: `BoTable::create()` called
`phx_os_mem_info()` while holding `BoTable::lock_`. It now resolves the mapping and zeroes the allocation
before taking the lock; the `ibMcAddress()` resolver (which also called `phx_os_mem_info` under the lock)
is deleted.

## Two placement shapes

| Mode | Flag | Packet | Address space |
|---|---|---|---|
| Default GPUVM | `PHXN_VCN_F_GPUVM` | 24-dword VM-flush prefix + `INDIRECT_BUFFER(vmid 8..15, client VA)` | Client page tables |
| Coherent all-MC | `PHXN_VCN_F_COHERENT_MC` | `INDIRECT_BUFFER(vmid 0, MC address)`, no prefix | Kernel VRAM arena, MC |

The GPUVM shape is byte-for-byte the Stage 5M control shape (non-resetting). `placeDecodeSubmission()` is
unchanged; `placeDecodeSubmissionMc()` emits the second shape with `vmid 0` and `fenceMcAddr`.

## Design

* **Arena owner**: `PhxBringup::VcnHw` reserves a pool above the VCN kernel windows, starting at the next 2 MiB
  boundary. The pool is sized to what the **CPU-visible BAR0 aperture actually leaves there**
  (`core/vcn/vcn_arena.h`), capped at `2 × PHXN_VCN_MAX_MC_ARENA`; both the aperture and the MC carve-out must
  cover it. On the live 780M (`phx-fb-aper-len` = 256 MiB, windows end ≈ 197 MiB) that is ≈ 58 MiB, enough for a
  1080p/16-DPB context but not 4K. (Stage 7A: the original fixed 2 × 128 MiB pool could never fit a 256 MiB
  aperture, so every coherent create failed and the transport fell back to GPUVM in Stage 6H.)
* **MC address**: `mc = fbMcBase + offset`; `ctx_out.arena_va` returns it and `ctx_out.arena_bytes` the
  length. `ctx_out.vmid` is 0 and `ctx_out.reserved` has `PHXN_VCN_CTX_F_MC_ARENA` (output-only flag).
  Existing fields did not move; the struct stays 64 bytes.
* **Quotas**: one context ≤ 128 MiB (`PHXN_VCN_MAX_MC_ARENA`), one connection ≤ 128 MiB (one full
  arena), device pool 256 MiB. Stage 6F raised the per-context cap from 64 MiB so a high-reference 1080p
  stream (32 DPBs) or a 4K stream (9 DPBs) fits; 4K with 10 DPBs is the first size over the bound.
  `Device::ctxArenaBytes()` charges stack + context + fw_shared + ring + fence + DPB frames + output frame.
  1080p NV12 with 16 DPBs is ≈ 51 MiB (fits); 4K with 16 DPBs is > 190 MiB (refused).
* **I/O**: selector 126 (`PHXN_SEL_VCN_ARENA_IO`, input/output `phxn_vcn_arena_io`, 1056 B) performs a
  bounded (≤ 1024 B) CPU copy into or out of the arena with HDP drain/sfence. Only a coherent context
  accepts it. No kernel address is exposed. It works with the same connection-lifetime grant as the other
  VCN selectors, so it does not need root or `phxdebug`.
* **Submit**: `Device::submit(connId, in, covered, awake, out)` — the `covered` VA check is required only
  in GPUVM mode. In coherent mode `in.ib_va` must lie inside `[arenaMcBase, arenaMcBase + arenaMcBytes)`
  (checked under the device lock), `covered` is irrelevant, and no MMHUB page table is programmed. A
  coherent context is skipped by `reprogramLive()`.
* **Preserved Stage 5K MMHUB invariants**: no `initMmhubOnce`, no `wrRaw`/`writeRegRaw`, per-VMID
  `VM_CONTEXT` with `kMmhubCtxCntlValue == 0x00000007`, forced `dpgStop()`, relative ringtest,
  `logTimeoutDiag()` before `recover()`.

## Userspace update required (`pr4-vcn-decode`, not edited here)

The existing `vcndecode --live` tool is the root/debug proof and does not use this ABI, so it remains
usable as-is. A non-root client (the `pr4-vcn-decode` transport/userclient) must be updated to:

1. Create the context with `flags = PHXN_VCN_F_COHERENT_MC` (no GPUVM/`F_MC`) and no page-table info.
2. Read `arena_va` (MC base) and `arena_bytes`, and sub-allocate IB, message, bitstream, DPB and output
   inside it; every pointer written into the IB must be `arena_va + offset`.
3. Replace the debug VRAM mmap read/write with selector 126 (`PHXN_SEL_VCN_ARENA_IO`), 1024 bytes per
   call, for uploading the buffers and reading the result.
4. Submit with `ib_va = arena_va + ib_offset`; do not run the `ibCovered()`/`ibMapped()` VA check.

Until that lands, keep the current root `--live` path unchanged. This candidate does not alter the
existing GPUVM transport: a client that does not set `PHXN_VCN_F_COHERENT_MC` gets the same packets it
gets from the Stage 5K control build.

## Tests (offline, host)

* `make test-core` — 26 tests, ASan + UBSan, all pass. New coverage: coherent create reports `vmid 0`,
  arena base/size and the output flag; no `programVmid`; MC packet emission with no register traffic;
  out-of-arena IB and ring-space refusals with no kick and no packet bytes; bounded arena I/O read/write;
  per-context and per-connection 128 MiB caps (including a 1080p 32-DPB and a 4K 9-DPB accept, and
  a 4K 10-DPB refusal); clean `arenaFree` on release/destroy.
* `make test-core-tsan` — 7 tests, 0 races.
* `placeDecodeSubmissionMc()` unit test: `kMaxSubmissionDwordsMc == 74`, vmid 0, both address halves,
  wrap at wptr 900→960, and every refusal path leaves the ring untouched.
