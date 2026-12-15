# Item #77 — In-kernel MES/KIQ bring-up without `phxdebug=1` (B-35 / KI-05)

**Status: Stage 1 (offline) complete; Stage 2 (live) pending owner approval.**
`kKextBuild` stays `36`; legacy `src/phxbringup/PhxBringup.cpp` is untouched.

## Why

The GPU's queues were brought up at boot by userspace `tools/phxctl/mesboot` + `tools/phxctl/full.sh`, which
speak the **root-only debug selectors** (`100..114`) of `PhxBringup`. Those selectors are compiled behind the
boot-arg `phxdebug=1`, so `phxdebug=1` had to stay in `boot-args` for the whole uptime — exposing arbitrary root
MMIO/VRAM/doorbell writes (selector `108`, `109`, `110`) and queue adoption (`112`) for the life of the machine.

Item #77 moves the queue bring-up into the kernel behind one additive, root-only, **boot-latched** selector that
does not depend on `phxdebug=1`.

## Audit: who depends on `phxdebug=1`

| Script / tool | Selectors used | What it does | In-kernel replacement |
|---|---|---|---|
| `phxctl wreg 0xDE0/0xA802/0xA803` (`full.sh`) | `108` | three fixed registers (prelude) | selector 128 phase `prelude` |
| `mesboot gart` | `109`, `108` | GART PT (32768 PTEs), GCVM L2, invalidation, per-VMID SH_MEM | selector 128 phase `gart` |
| `mesboot mes` | `108` | CP_MES_CNTL ucode base + pipe reset/active | selector 128 phase `mes` |
| `mesboot kiqsched` | `109`, `108`, `110` | KIQ MQD/HQD (me3 pipe1 q0), B-34 CP init, scheduler MQD/HQD, MES `SET_HW_RESOURCES`, `ADD_QUEUE` compute/gfx | selector 128 phases `kiq`…`gfx` |
| `mesboot gfx` | `109`, `108`, `110` | gfx clear-state preamble, RLC_CSIB, gfx MQD, `ADD_QUEUE(gfx)` | selector 128 phase `gfx` |
| `mesboot claim` | `113` | `nmxgpu-claimed`, re-run matching | selector 128 op `CLAIM` |
| `mesboot ... ADOPT/ADOPT_GFX` | `112` | hand the working ring to `Scheduler::adopt` | selector 128 adopts both rings itself |
| `full.sh` (`mesboot "$1"`) | `102`, `109`, `110`, `112` | smoke tests + adoption | not needed for bring-up |
| **`bringup5.sh`** | **`100`, `101`, `104`, `105`, `106`, `107`** | **PSP ring/TOC/TMR, 17 `LOAD_IP_FW` blobs, `AUTOLOAD_RLC`, SMU `0x3/0x2/0x16`** | **NOT YET REPLACED** — see below |

**Key finding:** `bringup5.sh` is still a hard `phxdebug=1` dependency. The kernel's `psp13` block records the TOS
flag but **never issues `LOAD_IP_FW`** (verified: the only callers of `loadIpFw` are debug selector `105` and the
VCN-only selector `125`). The MES cannot run until the PSP has loaded the GC/MES/RLC/SDMA/IMU blobs, so
`phxdebug=1` **cannot be removed from `boot-args` yet**. Stage 1 removes the *queue-bring-up* half of the
dependency and leaves a single, precisely scoped staging dependency for Stage 2.

## What Stage 1 adds

### `src/phxbringup/core/ip/mes11_bootstrap.{h,cpp}` (+ `csb_gfx11.h`)
Pure, STL-free, `phx_os_*`-free C++ (the `GfxoffIo` seam pattern): the program owns the full hardware sequence and
talks to four primitives through `BootIo` (`rd`, `wr`, `vramWr`, `vramRd`, `doorbell`, `delayUs`, `sleepUs`). The
shell implements the seam over BAR0/BAR2; the ASan+UBSan tests implement it over a recording fake. The clear-state
preamble (`csb_gfx11.h`, 960 dwords, AMD MIT) is the same table the tools use.

Parity with `tools/phxctl/mesboot.c` (all pinned by `tests/core/test_mes11_bootstrap.cpp`):

| Step | mesboot | core |
|---|---|---|
| prelude | `0x0DE0=1`, `0xA802=0`, `0xA803=0x01000000` | same |
| GART | PT at `0x2400000`, 32768 × `(fbPhys + i*4K) \| 0x71`; VA window `0x7FFF00000000`; GCVM_L2 `0x00080e01/3/0x80130009/1/0x3fe0`; invalidation engines 0..17; VMIDs 1..15 | same |
| MES start | `CP_MES_CNTL` pipe reset/active, ucode base `0xFFFFFFFFF0005000 >> 2` | same |
| KIQ | MQD `0x2502000`, HQD me3 pipe1 q0, pq `0xd8308011`, doorbell `0x18` | same |
| **B-34** | `CP_MEC_DOORBELL_RANGE 0x0..0x450`, `CP_MAX_CONTEXT 7`, `CP_DEVICE_ID 1` **before** any queue | same (phase `CpInit` precedes `Sched`) |
| SDMA0 | halted unless `MESBOOT_SDMA=1`; read-back, restore halt on mismatch | halted unless flag bit 0; same read-back and restore; `sdmaVerified()` reports the outcome |
| scheduler | MQD `0x2512000`, HQD me3 pipe0 q0, shared ring pq `0xD8308909`, doorbell `0x16` | same |
| `SET_HW_RESOURCES` | 64-dw frame at `SCH_RING` + 64-dw `QUERY`, status at `SCH_WB+64`, fence at `SCH_WB+32`, masks `0xff00/0xff00/0xc/2/0xfc`, flags `0x447`, bases `0x1260/0xA000/0x2402c00`, `0x13200/0x1a000/0x2408800`, `0x10a0/0x240a000` | same |
| `ADD_QUEUE` compute | doorbell 6, MQD `0x2542000`, wptr VA `CMP_WB+16`, `queue_type=1`, `map_legacy_kq` | same |
| `ADD_QUEUE` gfx | doorbell `0x116`, gfx MQD at `0x2575000` (mesboot's own table, `RB_BUFSZ 2048 dw`), `CP_RB_DOORBELL_RANGE 0x458..0x7f8`, RLC_CSIB `0x2576000`/960 dw, CSB in ring, wptr/doorbell 960 | same |
| adoption | `SEL_DBG_ADOPTQ` from userspace | `Scheduler::adopt` inside the same selector; bits `ComputeQueue\|GfxQueue` |

Documented, intentional differences from `mesboot gfx`:
* mesboot appends two **test** packets after the clear-state preamble (wptr `969`); the kernel writes the CSB
  only (`wptr 960`) and kicks it. It never emits an arbitrary test payload.
* a failed SDMA read-back restores the halt bit and continues (mesboot does the same); it is reported through
  `MesBootstrap::sdmaVerified()`, never as "SDMA0 running".

### Selector 128 — `PHXN_SEL_BOOT_BRINGUP`
`PhxNativeABI.h`, `PhxV2Tables.h` (selector table + `kSelectorCount == 35`), `PhxNativeClient.{h,cpp}`,
`PhxBringupService.{h,cpp}`.

* Shape: **exactly 2 scalars in, 8 scalars out, no structure in or out** — there is no channel for an address,
  offset, opcode, payload or geometry. The geometry is derived from the live framebuffer registers (`phx-fb-*`)
  and validated against the proven layout (`0x8000000000` MC base, 16 MiB aligned physical base/size, 256 MiB
  aperture, derived table/default/system-aperture fields).
* Root only (`privileged_`), checked before shape or op.
* Ops: `0 LAYOUT` (read-only), `1 BOOTSTRAP`, `2 CLAIM`, `3 STATUS` (read-only).
* Flags (op 1 only): `0` (SDMA0 stays halted) or `0x1` `UNHALT_SDMA`; any other bit → `kIOReturnBadArgument`.
* One-shot: the shell CASes `bootState_` (0 → 1) before the first write and the core latches in `bootstrap()`
  before the first callback. A second call answers `kIOReturnExclusiveAccess` (`kIOReturnBusy` while the first is
  still running) and performs **zero** writes; a geometry that is not the proven layout answers
  `kIOReturnUnsupported` with zero writes and does not consume the one shot.
* On success: `Scheduler::adopt` for compute then gfx, `phx-startup` gains `ComputeQueue|GfxQueue`, and
  `phx-boot-state` = 2 (3 on failure, latched).
* Not behind `phxdebug=1`, present in every build, like selector 125.

### `tools/phxctl/phx_boot_bringup.c`
CLI over selector 128: `layout | boot [--sdma] | claim | status`. Exit 0 ok, 1 usage, 74 step failed, 77 not root.

### `tools/phx_v2_startup.py`
* `--in-kernel-boot` / `--legacy-boot` select the queue path; `in_kernel_boot` is a config key (default `false`,
  so existing configs and the legacy fallback are unchanged).
* In-kernel mode refuses unless `phx-startup` reports both queue bits, runs `phx_boot_bringup boot`, re-checks the
  bits, and claims with `phx_boot_bringup claim`. `mesboot`/`full.sh` are never invoked.
* `--no-phxdebug-plan` prints the exact edit (read-only): the boot-args token list without `phxdebug=1`, the two
  startup configs whose `sealed_contract.boot_args_sha256` must be recomputed **in the same change**, and the
  one-line rollback.

## Remaining Stage 2 gate: firmware staging

`bringup5.sh` cannot run without `phxdebug=1`. Stage 2 must add a bounded, root-only staging selector (proposed
**129**, modeled on selector 125) before `phxdebug=1` can be removed:

* `op 1 STAGE_CHUNK(offset, bytes ≤ 4 KiB)` — identical bounds to selector 125's `fwStage` (fw_buf only, no
  addresses);
* `op 2 LOAD_ENTRY(index)` — a fixed 17-entry table of `{fwType, bufOffset, size}` matching `bringup5.sh`, one
  `LOAD_IP_FW` per entry, result latched (once per entry);
* `op 3 PRELUDE` — the fixed `psp destroy/create 0x1100000`, TOC (`raw 0x20`), TMR (`raw 0x5`), `AUTOLOAD_RLC`
  (`pspCtl 2`) and SMU `0x3/0x2/0x16`, all from the kernel's own geometry;
* `op 4 STATUS` — latched progress, no inputs.

Until that lands, Stage 2 deployment keeps `phxdebug=1` in `boot-args` and may already use selector 128 for the
queue half (`--in-kernel-boot`), with `bringup5.sh` still run first by the existing boot path.

## Deployment (Stage 2, pending owner approval) and rollback

1. Build the v2 kext (`sh src/phxbringup/v2/build.sh <MacKernelSDK>`), stage, sign, `renamex_np(RENAME_SWAP)`,
   regenerate `NMTrustList.kext`, rebuild AuxKC — per `AGENTS.md`.
2. Boot with build 36 and `phxdebug=1` still present; run `phx_boot_bringup layout` (expect `geometry_valid=1`)
   and `phx_boot_bringup boot` once (do **not** also run `mesboot`/`full.sh` in the same boot).
3. Only after the staging selector exists: apply `--no-phxdebug-plan`'s boot-args + reseal edit, reboot, run
   `phx_v2_startup.py --in-kernel-boot`.
4. Rollback: restore the previous boot-args token list and `boot_args_sha256` (one OpenCore edit), reseal,
   reboot. Nothing else was changed by this tool.

## Verification (Stage 1, offline)

```
taskpolicy -b nice -n 15 make -j2 test-core test-security
python3 -B tests/test_phx_v2_startup.py -v
python3 -B tests/test_phx_boot_bringup.py -v
env -u NVMTL_VCN_VT -u NVMTL_VCNVT taskpolicy -b nice -n 15 make -j2 test
sh src/phxbringup/v2/build.sh <MacKernelSDK>   # offline kext build, kKextBuild == 36
python3 -B tools/check_core_arch.py --audit-kext-bundle <staged>/PhxBringup.kext --kernel-sdk <MacKernelSDK>
```
