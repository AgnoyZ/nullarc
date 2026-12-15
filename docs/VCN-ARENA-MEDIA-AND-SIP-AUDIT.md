# ITEM #75 — VCN Coherent Arena 128 MiB Expansion, Real-Media Validation & SIP Minimal-Bits Audit

Stage 1 deliverable (strictly offline / read-only for the live system). Test host architecture:
macOS Tahoe 26.x (`x86_64`), AMD Radeon 780M (`gfx1103`), OpenCore + AuxKC with strict AMFI,
Lilu, `NMTrust.kext` + AuxKC `NMTrustList.kext`, `PhxBringup` v2 build 36, `PhxAccel.kext`, and
`PhxGPU` under `/System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU/`.
No live EFI, AuxKC, NVRAM, SIP, `/System`, `/Library`, `/Users/Shared`, LaunchDaemon or sysctl
mutation was performed in Stage 1.

---

## Part A — VCN Coherent Arena (58 MiB → 128 MiB) and Real Media Tooling

### A.1 Audit: sizing/allocation chain and why the live arena is 58 MiB

The coherent arena is a single contiguous cacheable-memory span used by the VCN 4.0.2 decoder and
encoder contexts. Its end-to-end chain is:

1. **Kernel policy / geometry** — `src/phxbringup/core/vcn/vcn_arena.h` defines the BAR0
   carve-out planner (`planArenaRegion`) and the coherent max (`PHXN_VCN_MAX_MC_ARENA = 128 MiB`,
   `kArenaMinPool = 58 MiB`). `src/phxbringup/v2/PhxBringupService.cpp` (`PhxBringup::VcnHw`)
   owns the one-shot pool:
   - `debug.phx_vcn_arena_source = 0` (kernel default): only the hardware-proven 58 MiB BAR0
     carve-out at `0x0C600000` (`207,618,048`).
   - `debug.phx_vcn_arena_source = 1`: opt-in 128 MiB high-UMA slice (`kVcnUmaOwnerId`, alignment
     `kArenaAlign`) with a 64 MiB high-UMA retry and then the 58 MiB BAR0 fallback.
   - `plannedArena()` reports the first candidate; `initCoherentIdentity()` reserves the first
     candidate that actually allocates and builds the coherent page table (`CoherentPageTable`)
     over it. The reservation is one-shot, performed when `initCoherentIdentity()` first runs
     (firmware staging / `vcnStageFw` op 2 / first `kernelRing()`); changing
     `debug.phx_vcn_arena_source` after a pool already exists does not resize it until teardown
     or reboot.
2. **Kernel allocation** — high-UMA candidates use `HighUmaAllocator::alloc(kVcnUmaOwnerId, …)`
   from the live admitted UMA pool; BAR0 candidates use the static carve-out offset from
   `planArenaRegion`. There is no scatter-gather path in the coherent arena: the pool is one
   contiguous span, and a failed UMA allocation simply tries the next candidate.
3. **Coherent page table / UserClient transport** — the pool and coherent page table are exposed
   through the VCN UserClient selectors (`126 ARENA_IO`, `127 BULK_IO`); the userspace transport
   (`src/vcn/phx_vcn_userclient_transport.cpp`) queries the published
   `phx-vcn-arena-pool-bytes` property and `src/vcn/phx_vcn_coherent_arena.h` computes
   `coherentDpbSlotsForStream()` / `coherentClientArenaBytes()` / `coherentKernelArenaBytes()`
   against that live budget.
4. **LaunchDaemon policy** — `tools/launchd/phx-vcn.sh` stages the firmware and sets
   `debug.phx_vcn_vt=1`. Before this change it never wrote `debug.phx_vcn_arena_source`, so the
   kernel default `0` kept the live pool at the legacy 58 MiB BAR0 carve-out.

**Live read-only observation (Stage 1):**

| Item | Live value |
|---|---|
| `debug.phx_vcn_arena_source` | `0` (kernel default, never changed by the old launchd script) |
| `phx-vcn-arena-backing` | `bar0-wb-chunk` |
| `phx-vcn-arena-pool-bytes` | `60817408` (58 MiB) |
| `phx-vcn-arena-off` | `207618048` (`0x0C600000`) |
| `debug.phx_vcn_vt` / `debug.phx_uma_vram` | `1` / `2` (2 = 4 GiB UMA, ~3776 MiB high-UMA pool) |
| `debug.phx_vcn_decodes` / `encodes` / `errors` | `12` / `18` / `0` |
| `phx-build` (IORegistry) | `36` |

Conclusion: the kernel already contained the opt-in high-UMA path and fallback logic; the sole
reason the live arena was 58 MiB was the launchd policy leaving `debug.phx_vcn_arena_source=0`
(nothing in the kernel, UserClient ABI, or transport forced the legacy size).

### A.2 128 MiB implementation (safe, fail-closed, backward compatible)

Changes made:

- **Pure ordered candidate planner** — `src/phxbringup/core/vcn/vcn_arena.h`:
  `planCoherentArenaCandidates(highUmaRequested, umaAvailable, windowsEnd, aperLen, fbSize,
  maxArenaBytes, out, maxCandidates)` returns:
  1. high-UMA `maxArenaBytes` (128 MiB) when requested and UMA is available and `>= 58 MiB`;
  2. high-UMA `maxArenaBytes / 2` (64 MiB) when requested and UMA is available;
  3. BAR0 `planArenaRegion(...)` (legacy 58 MiB at `0x0C600000`) when that geometry fits.
  When `debug.phx_vcn_arena_source=0`, or UMA is unavailable, only the BAR0 candidate is returned.
  A zero/empty candidate list is fail-closed. The helper is pure and host-unit-testable.
- **Kernel integration** — `src/phxbringup/v2/PhxBringupService.cpp`:
  `VcnHw::plannedArena()` and `VcnHw::initCoherentIdentity()` both use the planner. The
  initialization loop tries 128 MiB UMA → 64 MiB UMA → 58 MiB BAR0, records the actual backing
  (`uma-wb-chunk` / `bar0-wb-chunk` as applicable), and only marks `arenaRefused_` + returns
  `NoResources` if no candidate can be reserved. No `SYSCTL_PROC` handler was added or changed
  (existing handlers still return `EBUSY` rather than `EAGAIN`), `kKextBuild` remains `36`,
  legacy `src/phxbringup/PhxBringup.cpp` is untouched, and the UserClient ABI is unchanged.
- **Launchd control** — `tools/launchd/phx-vcn.sh`:
  - defaults `ARENA_SOURCE="${PHX_VCN_ARENA_SOURCE:-1}"` (enable 128 MiB high-UMA by default);
  - honors `PHX_VCN_ARENA_BAR0_SWITCH` default `/Users/Shared/gpu/phxvcn-arena-bar0` — if that
    kill-switch file exists, source is forced to `0` (legacy 58 MiB BAR0);
  - before firmware staging writes `debug.phx_vcn_arena_source` only when it differs from the
    requested value, logs a warning on older kernels where the sysctl is absent, and reports the
    observed backing/pool at the end;
  - if firmware is already loaded and source `1` was requested, logs that a pool change takes
    effect on the next reboot/teardown; warns if the resulting backing is not `uma-*` (graceful
    BAR0 fallback) or is UMA but not 128 MiB (degraded 64 MiB).
- **Kill switch metadata/docs** — `tools/installer/nullarc_lib/model.py` adds
  `/Users/Shared/gpu/phxvcn-arena-bar0` to `KILL_SWITCHES`; `docs/INSTALL.md` and
  `tools/installer/README.md` document it.

**Memory / stability considerations.** The 128 MiB pool is charged to the already-admitted high-UMA
pool (`debug.phx_uma_vram=2`), allocated with 2 MiB alignment and owner `VCNA`; it is zeroed in
bounded chunks and keeps no permanent VA alias map. If UMA is disabled or has insufficient free
space, the allocator falls back to 64 MiB UMA and then 58 MiB BAR0, so the legacy configuration
remains a first-class degraded/fallback mode. H.264 and HEVC/Main10 budgets are unaffected by the
larger cap; no decoder/encoder ABI or staging format changes are required.

### A.3 Exact 1080p slot/budget math (refs = 8)

`coherentDpbSlotsForStream()` is clamped to `PHXN_VCN_MAX_MC_ARENA = 128 MiB` and refuses when
either the client high-water bytes exceed the pool or no slot count charges within the pool.

| 1080p stream (refs=8) | slots @ 58 MiB | slots @ 128 MiB | client high-water bytes | kernel charge @ 128 MiB |
|---|---:|---:|---:|---:|
| VP9 Profile 0 8-bit | 14 | 14 | 44,550,912 | 47,362,048 |
| VP9 Profile 2 10-bit | 0 (refused) | 11 | 73,861,888 | 75,329,536 |
| AV1 Main 8-bit | 0 (refused) | 22 | 70,104,832 | 72,265,728 |
| AV1 Main 10-bit | 0 (refused) | 15 | 99,350,272 | 100,216,832 |

VP9 8-bit already fits 58 MiB; VP9 10-bit, AV1 8-bit and AV1 10-bit need the 128 MiB pool.
4K VP9/AV1 (refs=8) remains refused even at 128 MiB because the 8-slot reference-frame map is
still insufficient within 128 MiB; callers must fail closed, not over-subscribe.

**Tests added/updated:**

- `tests/core/test_vcn_arena.cpp`:
  - `testCoherentCandidateFallbackChain()` pins the candidate order (128 MiB UMA → 64 MiB UMA →
    BAR0 58 MiB at `0x0C600000`), source=0 BAR0-only, UMA-unavailable BAR0-only, `aperLen=0`
    UMA-only, zero cap / null output, short output buffer, and fail-closed empty list.
  - `testCoherentArenaOomFailsClosed()` verifies no planned pool and an arena-allocation refusal
    both return `NoResources`, publish no handle/context, and perform no power-up.
- `tests/test_phx_vcn_userclient_transport.cpp`:
  - Extended `testCoherentPoolFitsRequiredStreams` with 1080p VP9 8-bit/10-bit and AV1 8-bit/10-bit.
  - `testVp9Av1_1080p128MiBAcceptanceAndOom()` asserts the slot table above, client ≤ kernel
    charge ≤ 128 MiB, 128 MiB fake-kernel open with `arenaBytes == charge`, refusal on a bypassed
    58 MiB pool, and fail-closed OOM refusal on a full 128 MiB pool (`arenaCreateNoResources`):
    one coherent create attempt, no BO/GEMVA, no service.

### A.4 Reproducible Real Media / AVFoundation + VideoToolbox tooling

Added `tools/vcn/vcn_media_probe.mm` (standalone Objective-C++ using only the local macOS SDK) and
`tools/vcn/vcn_media_e2e.sh` (builds under `build/vcn_media_probe` and runs). No external downloads
or `ffmpeg` are required.

**Offline / dry-run (default, `--dry-run`, Stage 1 verified):**

- Pure CPU checks only: never creates a VT session, never touches IOKit or a GPU.
- Verifies legacy 58 MiB and max 128 MiB constants and the 1080p VP9/AV1 8/10-bit slot/budget
  table (including client ≤ kernel charge ≤ 128 MiB).
- Builds deterministic synthetic H.264 High 320x240, HEVC Main/Main10 1080p parameter sets and
  IDR NALs, VP9 Profile 0/2 1080p key samples, AV1 Main 8/10-bit 1080p key OBUs, validates
  `CMVideoFormatDescription` creation/dimensions for `avc1`/`hvc1`/`vp09`/`av01`, and checks
  deterministic FNV-1a hashes.
- `--emit-fixtures <dir>` optionally writes deterministic Annex-B `.h264`/`.h265` and IVF
  `.ivf` files for external inspection.

**Stage 2 live mode (`--live`, not run in Stage 1):**

- Reads live `debug.phx_vcn_{vt,arena_source,decodes,encodes,errors,resets,ctx_active}` and
  PhxBringup `phx-build`, `phx-vcn-arena-backing`, `phx-vcn-arena-pool-bytes`, `phx-vcn-arena-off`,
  `phx-vcn-arena-state`; `--expect-pool-mib 128` enforces a 128 MiB high-UMA pool.
- Defaults the canonical `NVMTL_VCNVT=1` / `NVMTL_VCN_VT=1` gate only when no explicit gate env
  (`NVMTL_VCNVT`, `NVMTL_VCN_VT`, `NMXVT`, `PHXVCNVT_REAL`) is set; explicit opt-outs are preserved.
- Loads `/Library/GPUBundles/nvmtl/libphxvcnvt.dylib` (`--plugin <path|none>`, `--no-plugin`),
  registers decoders/encoders at rating 1500, checks `PhxVcnVtDecoderAbiAvailable()` /
  `PhxVcnVtEncoderAbiAvailable()` and factory-call deltas.
- **Encode**: creates H.264 8-bit, HEVC 8-bit and HEVC Main10 clips at default 1920x1080/3 frames
  with `VTCompressionSession` (Require hardware in strict mode; Enable in `--allow-software`),
  verifies `UsingHardwareAcceleratedVideoEncoder` and plugin encoder factory selection, and muxes
  the resulting samples into QuickTime `.mov` files with `AVAssetWriter` (passthrough input with
  source format hint; `--keep-clips <dir>` retains them).
- **Decode**: demuxes each `.mov` with `AVAssetReader` (compressed samples) → strict
  `VTDecompressionSession` (Require hardware), checks `UsingHardwareAcceleratedVideoDecoder`,
  plugin decoder factory calls, frame count/errors, dimensions/pixel format, and luma content
  integrity (mean/min/max/hash and expected pattern range for 8-bit NV12 / 10-bit P010). A second
  `AVAssetReader` pass with pixel-format output settings verifies the direct AVFoundation decode
  path and frame count. Zero-sample marker buffers emitted by file-backed `AVAssetReader` around
  real track samples are skipped in both passes.
- **1080p VP9/AV1**: default is preflight session creation (Require/Enable hardware) to exercise
  the plugin's `decoderStartSession` + coherent-arena pool planning/context-create without
  submitting synthetic bytes to VCN firmware; `--synthetic-vp9av1` opts into submitting the
  synthetic key samples. `--input <file.ivf|.mp4|.mov>` decodes supplied real clips; IVF supports
  VP9/AV1 with `--input-bit-depth 8|10` and optional `--input-width/--input-height`. On macOS
  x86_64, `VTIsHardwareDecodeSupported(vp09) == false` and the VT broker returns
  `-12906` (`kVTCouldNotFindVideoDecoderErr`) before calling the registered `vp09` factory; the
  probe logs that as `[INFO]` for VP9 (Item #69), while AV1 preflight remains a strict assertion
  because AV1 still reaches `libphxvcnvt`. Item #79 proved the cause is VT decoder selection:
  on Intel macOS the platform codec set has no `vp09` entry, so `VTDecompressionSessionCreate`
  rejects `vp09` before consulting any dynamically registered factory (a throwing stub registered
  for both codecs is called for `av01` but never for `vp09`; unknown `ZZZZ`/`VP90`/`vp08` behave
  like `vp09`). Registration succeeds and `VTCopyVideoDecoderList` lists the plugin entry, so this
  is an OS framework boundary, not a plugin registration bug; see
  [VCN-AV1-VP9-AND-BENCH-REPORT.md](VCN-AV1-VP9-AND-BENCH-REPORT.md).
- **Fallback**: an unsupported HEVC Range-Extension (`profile_idc=4`) format description is offered
  to VideoToolbox to verify the plugin declines cleanly and VCN errors do not change; `--no-plugin`
  and `--allow-software` verify the software-fallback path.
- **Counters**: polls `debug.phx_vcn_encodes`/`decodes` (PM tick) for increases after hardware work,
  fails if `debug.phx_vcn_errors` or `debug.phx_vcn_resets` increase.

Usage:

```sh
# Stage 1 offline verification (no GPU/VCN/IOKit)
tools/vcn/vcn_media_e2e.sh --dry-run

# Optional deterministic fixtures
tools/vcn/vcn_media_e2e.sh --dry-run --emit-fixtures /tmp/vcn-fixtures

# Stage 2 hardware run on the 128 MiB arena
tools/vcn/vcn_media_e2e.sh --live --expect-pool-mib 128

# Stage 2 with real IVFs / fallback checks
tools/vcn/vcn_media_e2e.sh --live --expect-pool-mib 128 \
  --input /path/to/real_av1_10bit_1080p.ivf --input-bit-depth 10
tools/vcn/vcn_media_e2e.sh --live --no-plugin --allow-software
```

---

## Part B — Strict AMFI + NMTrust SIP Minimal-Bits Audit (strictly read-only)

### B.1 Live read-only security state

Observed via read-only inspection commands on the reference stack (no values changed):

| Check | Live result |
|---|---|
| `csrutil status` | `System Integrity Protection status: disabled.` |
| `csrutil authenticated-root status` | `Authenticated Root status: disabled` |
| `nvram csr-active-config` | `%7f%08%00%00` → little-endian bytes `7F 08 00 00` → mask `0x0000087F` |
| `nvram boot-args` | Contains `phxdebug=1 phx780m=1 phx_uma_vram=2`; **no** `amfi=0x80`, `amfi_get_out_of_my_way`, `-amfipassbeta` |
| Loaded kexts / AuxKC | Lilu 1.7.3, `NMTrust.kext`, `PhxBringup` v2 (build 36), `PhxAccel.kext`, AuxKC `NMTrustList.kext`; **no** `AMFIPass.kext` |
| `debug.nmtrust_routed` / `_hashes` / `_allowed` / `_passed` / `_elsewhere` | `2` / `7` / `292` / `214585` / `0` |
| `debug.phx_vcn_vt` / `debug.phx_uma_vram` | `1` / `2` |
| `phxfb-boot` NVRAM arming | present (`1` on the audited boot; one-shot consumed by `PhxAccel` start) |
| Repository installer contract | `tools/installer/nullarc_lib/model.py` `require_sip_relaxed()` requires `csrutil status` to report `disabled`; `docs/INSTALL.md` documents `csr-active-config = 7F080000` as required for AuxKC and PhxGPU deployment |
| `boot_args_sha256` contract | `tools/phx_v2_startup.py` hashes only the `nvram boot-args` string (see B.4) |

The stack therefore runs **strict AMFI** (Library Validation and signing checks remain on).
`NMTrust.kext` only routes AMD-driver library-validation/mmap checks for allow-listed CDHashes in
the driver folders; it does not disable AMFI globally and does not change SIP kext-trust bits.

### B.2 Complete SIP (`csr-active-config`) bit truth table

Bits are little-endian in NVRAM/OpenCore `<data>` (bytes `01 08 00 00` = mask `0x00000801`).

| Bit | Name | Live (0x87F) | NullArc v0.4.0+ runtime requirement | Install/update requirement | Recommendation target |
|---:|---|---|---|---|---|
| `0x001` | `UNTRUSTED_KEXTS` | ON | **Required at boot/runtime.** OpenCore kext injection and ad-hoc signed `PhxAccel.kext` / `NMTrustList.kext` in AuxKC are not Apple-trusted kexts; strict AMFI does not replace this SIP exception. | Required | Keep `0x001` in runtime and install/update masks. |
| `0x002` | `UNRESTRICTED_FS` | ON | **Required for the deployed layout.** PhxGPU lives under the protected `/System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU/` path and install/update scripts write protected locations; also required for AuxKC management flows. | Required | Keep `0x002` in both masks. |
| `0x004` | `TASK_FOR_PID` | ON | **Not required.** Debug/introspection permission only; no NullArc runtime component relies on attaching to other processes. | Not required | Drop in runtime candidate (`0x803`); can drop for install/update once installer regression-tested. |
| `0x008` | `KERNEL_DEBUGGER` | ON | **Not required.** No kernel debugger is attached in normal operation; fault recovery uses existing kernel/launchd paths. | Not required | Drop. |
| `0x010` | `APPLE_INTERNAL` | ON | **Not required.** Internal-install marker only. | Not required | Drop. |
| `0x020` | `UNRESTRICTED_DTRACE` | ON | **Not required.** Only for dtrace-based kernel debugging/profiling. | Not required | Drop. |
| `0x040` | `UNRESTRICTED_NVRAM` | ON | **Not required for kext/GPU runtime, but verify NVRAM helpers.** `phx-m2-rearm.sh` writes `nvram phxfb-boot=1` and `IONVRAM-FORCESYNCNOW-PROPERTY=phxfb` at runtime; if those writes fail without this bit, keep `0x040` (runtime mask `0x843`). | Possibly needed for installer/NVRAM/recovery flows | Drop from minimal runtime candidate only after Stage 2 verifies `phx-m2-rearm.sh`; keep in conservative install/update mask. |
| `0x080` | `DEVICE_CONFIGURATION` | OFF | **Not required.** Would only relax kernel/device configuration protections. | Not required | Keep OFF. |
| `0x100` | `ANY_RECOVERY_OS` | OFF | **Not required.** Would allow untrusted recovery OS booting; no NullArc dependency. | Not required | Keep OFF. |
| `0x200` | `UNAPPROVED_KEXTS` | OFF | **Not required and security-sensitive.** Would weaken kext approval beyond the ad-hoc kext path already covered by `0x001`; incompatible with the strict-AMFI posture. | Not required | Keep OFF. |
| `0x400` | `EXECUTABLE_POLICY_OVERRIDE` | OFF | **Not required.** Executable-policy override is not used; AMFI/NMTrust handles the driver allow-list. | Not required | Keep OFF. |
| `0x800` | `UNAUTHENTICATED_ROOT` | ON | **Required for current unsealed-root deployment.** `PhxGPU` is deployed into the protected system path and the system volume is booted with authenticated-root disabled; removing `0x800` while that layout is in use risks failing to boot the modified root or breaking AuxKC deployment. | Required for deployment/update | Keep `0x800` in both masks; any trial removing it requires re-sealing/re-hosting PhxGPU and is out of scope for this stack. |

### B.3 Concrete SIP target masks

All values are 4-byte little-endian NVRAM data:

| Target | Mask | NVRAM bytes | OpenCore `<data>` base64 | Bits set |
|---|---:|---|---|---|
| Current live / conservative install+update | `0x0000087F` | `7F 08 00 00` | `fwgAAA==` | `0x001,0x002,0x004,0x008,0x010,0x020,0x040,0x800` |
| **Minimal runtime candidate (Stage 2 A/B)** | `0x00000803` | `03 08 00 00` | `AwgAAA==` | `0x001,0x002,0x800` |
| Fallback minimal runtime if `0x040` is needed for NVRAM arming | `0x00000843` | `43 08 00 00` | `QwgAAA==` | `0x001,0x002,0x040,0x800` |
| Not recommended (sealed-root-only experiment) | `0x00000003` | `03 00 00 00` | `AwAAAA==` | `0x001,0x002` — would drop `0x800`; not compatible with the current unsealed `/System/.../PhxGPU` deployment |

**Recommended split:** keep the install/update/rollback mask at the current documented
`0x0000087F` (`7F080000`, `fwgAAA==`) until Stage 2 proves the reduced mask through a full rebuild
and boot. Trial the minimal runtime mask `0x00000803` (`03080000`, `AwgAAA==`) next, verifying:
1. `csrutil status` still reports `disabled` (required by `require_sip_relaxed()`), and
   `csrutil authenticated-root status` is `disabled`;
2. all required kexts still load, NMTrust counters stay healthy (`routed=2`, `hashes>=7`,
   `allowed>0`, `elsewhere=0`), no AMFIPass/AMFI bypass args exist;
3. PhxGPU/Metal/VideoToolbox VCN decode/encode still work and `debug.phx_vcn_errors` stays `0`;
4. `phx-m2-rearm.sh` can still arm `phxfb-boot=1` and commit/remove it (`0x040` check).

If any of (1)–(4) fails, restore the backup EFI and, if only NVRAM arming failed, trial `0x843`
(`43080000` bytes `43 08 00 00`, `QwgAAA==`) before reverting to `0x87F`.

### B.4 Interaction with `boot_args_sha256`

`tools/phx_v2_startup.py` computes `boot_args_sha256` in `_hidpi()` as
`sha256_text(nvram boot-args)`, where `boot_args()` runs `nvram boot-args`, takes the text after
the tab, and strips the trailing newline. The sealed contract stores only that digest
(`boot_args_sha256` + `prepared_boot`).

`csr-active-config` is a separate NVRAM variable in the Apple NVRAM GUID
`7C436110-AB2A-4BBB-A880-FE41995C9F82`. Changing only `csr-active-config` (in OpenCore
`NVRAM → Add → 7C436110-...` and its `NVRAM → Delete` entry) **does not change the `boot-args`
string and does not change `boot_args_sha256`**; no startup-config digest update is needed for a
SIP-only trial. If the trial also edits `boot-args`, both `startup-config.m2.json` and
`startup-config.trial.json` must be updated to the new digest before reboot (per `docs/INSTALL.md`
§1).

### B.5 Reversible OpenCore trial and rollback procedure (NOT applied in Stage 1)

**Preconditions / backup (offline planning; no changes performed in Stage 1):**

1. Keep a bootable USB EFI backup and a verified copy of the current `EFI/OC/config.plist`; record
   its SHA-256. Also back up `/Library/Extensions/NMTrustList.kext` and
   `/Library/KernelCollections/AuxiliaryKernelExtensions.kc` (with timestamps) for the rollback path.
2. Read-only baseline dump (store outside the repository; do not commit machine identifiers):
   ```sh
   csrutil status
   csrutil authenticated-root status
   nvram csr-active-config
   nvram boot-args
   kextstat | grep -iE 'Lilu|NMTrust|PhxBringup|PhxAccel|PhxCPPC'
   kmutil inspect -a x86_64 -A /Library/KernelCollections/AuxiliaryKernelExtensions.kc
   sysctl debug.nmtrust_routed debug.nmtrust_hashes debug.nmtrust_allowed debug.nmtrust_elsewhere debug.nmtrust_passed
   sysctl debug.phx_vcn_vt debug.phx_vcn_arena_source debug.phx_vcn_errors
   ```

**Stage 2 trial (requires explicit owner authorization):**

3. Edit `EFI/OC/config.plist` → `NVRAM → Add → 7C436110-AB2A-4BBB-A880-FE41995C9F82 →
   csr-active-config`: change `<data>fwgAAA==</data>` (`0x0000087F`) to
   `<data>AwgAAA==</data>` (`0x00000803`). Ensure `csr-active-config` remains listed under
   `NVRAM → Delete` for the same GUID so the updated value wins over any existing NVRAM copy.
   Do not change `boot-args`, `SecureBootModel`, or kext ordering in this step.
4. Validate with `ocvalidate EFI/OC/config.plist` (must report 0 issues). Do not overwrite the USB
   backup.
5. Reboot normally. If boot fails before userspace, boot the USB backup EFI and proceed to
   rollback.
6. Verify after boot:
   ```sh
   nvram csr-active-config          # expect raw bytes 03 08 00 00 / mask 0x00000803
   csrutil status                   # expect disabled
   csrutil authenticated-root status # expect disabled
   kextstat | grep -iE 'Lilu|NMTrust|PhxBringup|PhxAccel|PhxCPPC'
   kmutil inspect -a x86_64 -A /Library/KernelCollections/AuxiliaryKernelExtensions.kc
   sysctl debug.nmtrust_routed debug.nmtrust_hashes debug.nmtrust_allowed debug.nmtrust_elsewhere
   sysctl debug.phx_vcn_vt debug.phx_vcn_errors
   tools/vcn/vcn_media_e2e.sh --live --expect-pool-mib 128   # after the arena change is staged
   ```
   Also check `nvram boot-args` unchanged and `phx-m2-rearm.sh` can arm/commit `phxfb-boot=1`
   (if blocked, record the failure and use the `0x843` fallback mask for the next trial).

**Rollback (exact and reversible):**

7. Restore `EFI/OC/config.plist` from the pre-trial backup (or boot the USB backup EFI and copy
   `config.plist` back), then run `ocvalidate` and confirm the restored file contains
   `csr-active-config` = `fwgAAA==` (`0x0000087F`) and the original `boot-args`.
8. Reboot; verify `nvram csr-active-config` again reports bytes `7F 08 00 00`
   (`0x0000087F`), `csrutil status` is disabled, all kexts/NMTrust counters match the baseline,
   and GPU/VCN health counters remain error-free. If a partial change was made to `boot-args` or
   startup configs, restore their pre-trial backups too. No Stage 1 work performed any of these
   writes.

---

## Stage 2 trial recommendations (summary)

1. **Arena expansion:** back up the live launchd script and EFI; deploy the updated
   `tools/launchd/phx-vcn.sh` to `/Library/Application Support/Nullarc/phx-vcn.sh` (backup first);
   ensure `/Users/Shared/gpu/phxvcn-arena-bar0` is absent; reboot or tear down/re-stage VCN so
   `initCoherentIdentity()` runs with `debug.phx_vcn_arena_source=1`. Verify `phx-vcn-arena-backing`
   is `uma-wb-chunk`, `phx-vcn-arena-pool-bytes = 134217728` (128 MiB), and `phx-vcn-arena-off`
   is a valid high-UMA offset; confirm fallback by creating the kill switch and rebooting to
   `bar0-wb-chunk` / `60817408` (58 MiB). Then run `tools/vcn/vcn_media_e2e.sh --live
   --expect-pool-mib 128` plus supplied real VP9/AV1 1080p IVF clips (`--input`) and
   `--synthetic-vp9av1` only after preflight passes.
2. **Media matrix:** run H.264 High 8-bit, HEVC Main 8-bit, HEVC Main10 10-bit encode/decode
   through AVFoundation/VideoToolbox, verify hardware properties, plugin factory selection, frame
   integrity, counter deltas, and zero `debug.phx_vcn_errors`/`resets`; repeat with `--no-plugin
   --allow-software` for fallback.
3. **SIP minimization:** first run the `0x00000803` runtime-mask A/B trial above with full backup
   and the exact rollback steps; keep `0x0000087F` for install/update until the reduced mask passes
   `csrutil status`, AuxKC/NMTrust, PhxGPU, VCN media, and `phx-m2-rearm.sh` checks. Never test
   `0x200`; keep `0x080`/`0x100`/`0x400` off.
