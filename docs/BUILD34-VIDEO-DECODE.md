# Build34 video decode integration

This workstream is source-only on the default `upstream34/vram-layout-fix`
branch. The plugin bridge is opt-in; the RADV capability patch below fails
closed. Neither is an AMD decoder implementation or evidence of hardware
decode support.

## NullMoth reference

The public `nullmoth/nvidia-macos-driver` head reviewed for this change is
`45040e97f705e7de684f8dac45ff71ade72a31ba`. Its plugin describes an AMD/Intel
Vulkan Video provider named `libnmxvt.dylib`, gated by `NMXVT=1`, and calls its
`NMXVT_Register(int)` entry point after selecting an AMD/Intel Vulkan device.
The public plugin also keeps NVIDIA-specific NVDEC registration separate.

The public source tree does not contain `libnmxvt.dylib`, its source, a build
recipe, or a standalone license/provenance record. The public v3.1 Mac release
archive also contains no `libnmxvt.dylib`. The changelog and plugin comments do
not agree on the advertised codec set. This change therefore does not import,
build, distribute, or claim any functionality from that library.

## Local bridge

`NVMTLDevice.m` can load a locally supplied `libnmxvt.dylib` beside the plugin
only when all of these conditions hold:

- The unified VCN opt-in gate is on: canonical `NVMTL_VCNVT=1` in
  `nvrm610.conf` or the environment, or a legacy `NVMTL_VCN_VT=1`,
  `NMXVT=1`, or `PHXVCNVT_REAL=1` spelling. The first non-empty spelling in
  that order decides; an explicit `0` disables it. It is off by default.
  The same gate enables the production VCN UserClient transport in
  `src/vcn/phx_vcn_userclient_transport.cpp`.
- The selected Vulkan vendor is AMD (`1002`), and the process is not
  `WindowServer`.
- The library is a regular file owned by root, in a root-owned directory that
  is not group- or world-writable; symlinks are refused.
- The library exports `NMXVT_Register` and reports successful registration.

The bridge does not add `VTIsHardwareAccelerated`, register a decoder directly,
or change NVIDIA's existing registrations. The external provider owns codec
capability reporting and must itself fail safely so VideoToolbox can retain
its existing fallback.

The pinned Mesa source includes RADV's general VCN decoder implementation,
but its Darwin backend does not expose VCN queues: `AMDGPU_INFO_HW_IP_INFO`
fills only GFX and compute records. It also returns success for
`AMDGPU_INFO_VIDEO_CAPS` without writing result data. Mesa's shared capability
query treated those arrays as initialized, which could make advertised codec
support depend on uninitialized stack bytes. Patch
`mesa-patches-build34/0008-radv-zero-initialize-video-capabilities.patch`
initializes both result arrays to zero. On the Darwin no-data path this keeps
codec capabilities unsupported rather than inventing support. It does not
create a VCN queue, VCN firmware route, command submission path, VideoToolbox
provider, or hardware decode.

The AMD/Linux Vulkan profile records VCN 4.0.2 and video-decode extensions, but
that does not prove a macOS VCN route. Earlier local Zen observations used
software H.264/HEVC or FFVpx paths. Hardware decode stays unsupported and
unverified until a provenance-reviewed provider and a working Darwin VCN
submission path are available and a separate target-runtime decode test
demonstrates actual hardware acceleration.

The current source-only step adds a bounds-checked parser for the common AMD
VCN firmware container header. It accepts only the exact `vcn_4_0_2.bin`
profile/name pair, the expected 4.0 IP major/minor fields, a supported common
header revision, and an in-file nonempty payload range. Its synthetic CPU tests
cover valid and malformed metadata only. It neither validates firmware
provenance or CRC nor stages, loads, or executes the image. Firmware must not be
bundled or installed by this parser.

The current source-only step also adds a standalone VCN unified-ring encoder
for the `IB`, `FENCE`, `TRAP`, and `END` frame plus 64-dword ring alignment.
`place_unified_submission` checks ring geometry and free capacity before
writing, including wrap at the ring boundary. Like Linux's ring commit path, it
appends NOPs after the frame so the resulting write pointer obeys the VCN
ring's `align_mask = 0x3f` (64 dwords / 256 bytes); frame start itself need not
be aligned. Ring capacity is kept in dwords and one sentinel dword remains
unused. The command values/layout follow the Linux v6.16 VCN
encoder-ring ABI
(`amdgpu_vcn.h`, `vcn_v2_0_enc_ring_emit_ib`,
`vcn_v2_0_enc_ring_emit_fence`, and `amdgpu_ring_alloc`); no Linux driver
implementation was copied. CPU tests exercise encoding, alignment, validation,
wrap, capacity exhaustion, and no-write-on-rejection.

A further CPU-only helper encodes the zero-initialized VCN 4.0 shared structure
used by the Linux v6.16 VCN4 implementation. It lays out the unified-queue,
SMU DPM interface and VCN 4.0.2 DRM-key workaround fields at their reviewed
offsets, with compile-time size/offset assertions, an explicit APU/dGPU
selector and bounded output size. This is layout evidence only: it does not
allocate or map the shared buffer, attest firmware provenance, run the VCN
firmware initializer, write registers, or enable the queue. CPU tests validate
the expected fields, zeroed reserved bytes, and refusal without writes when the
output buffer is undersized. The separate RB_SETUP shared fields are only
initialized by Linux's VCN4 SR-IOV/VF startup path, so this native Radeon 780M
work does not emit or set those VF-only fields.

The unified submission encoder also supports up to a local safety cap of 64
indirect buffers in a single fence/trap/end frame, validates every IB before
writing any output, and retains ring wrap and capacity checks. This matches
the native ABI's repeated-IB packet shape, but does not prove RADV's IB chain
is semantically valid for VCN or that the kernel can execute it.

These helpers are not connected to an adopted VCN queue and do not implement
VCN VM flushes, firmware loading/validation, VCN startup and teardown, doorbell
routing, interrupt/fence retirement, or Vulkan decoded-picture/DPB ownership.
The CPU-only `encode_reg_wait`, `encode_reg_write`,
`encode_reg_write_reg_wait` and `encode_mmhub_vm_flush_core_sequence` helpers
mirror bounded Linux VCN command encodings. The last validates VMID and all
five register indexes plus 4 KiB page-table-base alignment, then encodes
semaphore acquire, page-table-base low/high writes, the invalidation request/
ACK write-and-wait sequence, semaphore release and a final page-table-low
wait. In Linux v6.16,
`vcn_v2_0_enc_ring_emit_vm_flush` first calls
`amdgpu_gmc_emit_flush_gpu_tlb` and then emits a `REG_WAIT` for the VMID's
page-table-base register. On this generation, the GMC helper derives its
request from the VM hub, writes both page-table-base halves and emits the
invalidation request/ACK sequence and MMHUB0 semaphore operations for the
native (non-VF) path. The 24-dword CPU helper mirrors those command shapes but
accepts caller-supplied register indexes and request bits; it does not derive
the MMHUB invalidate request fields from VMID/flush type, establish whether a
semaphore is required, identify the addresses for Darwin, or perform TLB
invalidation. Darwin currently has no adopted VCN ring/VM-hub register mapping,
so this core sequence is not a usable VM-flush route, and no GFX/compute flush
is treated as a substitute.

The pinned Mesa transport currently rejects non-GFX/compute IP submissions in
the exact-completion path, and the PhxBringup queue owner exposes only GFX and
compute rings. The Linux VCN 4.x reference uses a VCN unified queue; queue
startup requires VCN firmware/shared-state initialization, queue/ring setup and
VCN-specific register/doorbell state. Decode also needs a VCN completion source
and explicit decoded-surface/reference-picture lifetime management. The
existing PSP GFX firmware loader and GFX/compute ring path are not substitutes
for these VCN-specific operations. No VCN registers, firmware mailboxes, queue
state or GPU execution are changed by this step.

## VCN register plans and the vcnboot tool, November 28, 2026

`src/amd/phx_vcn40.h` adds the piece the sections above say was missing: the VCN-specific start and stop
sequences. It follows Linux `drivers/gpu/drm/amd/amdgpu/vcn_v4_0_3.c`, the file that implements
`vcn_v4_0_ip_block` — the block IP 4.0.2 binds to (`amdgpu_discovery.c`) — on its non-DPG paths,
`vcn_v4_0_3_start()` and `vcn_v4_0_3_stop()`.

- **Start plan, 45 steps**: software clock gating off, VCPU clock on, master interrupt off, LMI MC/UMC
  channels enabled, LMI_CTRL/MPC/mux setup, the three VCPU cache windows (firmware in the TMR, 128 KiB stack,
  512 KiB context) and the non-cache window (the shared page), both tiling registers, VCPU register access
  unblocked, reset released, the boot poll on `UVD_STATUS` bit 1, master interrupt on, then the ring: base,
  size, disabled, pointers zero, enabled. It stops there: no ring content, no write pointer, no doorbell.
- **Stop plan, 12 steps**: LMI clean wait, UMC stall and clean wait, VCPU blocked / held in reset / clock off,
  LMI UMC and LMI reset, status cleared, hardware clock gating.
- **Read-modify-write is data.** Each step carries `(clear, set)` so nothing is assumed about a register's
  current value, as Linux's `WREG32_P`.
- **76 constants against Linux.** `tests/phx_vcn40_expected.h` holds values parsed from
  `vcn_4_0_0_offset.h`, `vcn_4_0_0_sh_mask.h`, `amdgpu_vcn.h` and `psp_gfx_if.h`, each row naming its
  definition; `tests/test_phx_vcn40.cpp` requires every constant to match and every constant to have a row.
  The 4.0.0 and 4.0.3 headers agree on every register and mask used. They do not agree in general:
  `VCN_RRMT_CNTL` exists only in the 4.0.3 header, so it is deliberately absent — Linux's
  `vcn_v4_0_3_hw_init` reads it on a 4.0.2 part too, which lands on some other register (harmless, but a
  reminder that "the same driver file" is not "the same silicon").
- **Input validation.** Every runtime address is checked before one step is stored: page aligned, inside VRAM,
  the four driver-owned windows disjoint, the ring a power of two in 64..65536 dwords, the firmware payload no
  larger than the 16 MiB staging buffer. A refused build leaves an empty plan.

Two defects were found by the tests while this was written and are fixed: the first plan had 41 steps in a
40-step array and the overflow was only checked after the write; and the firmware size had no upper bound.

`tools/phxctl/vcnboot.cpp` runs the plans through debug selectors PhxBringup already has (READREGS 2,
VRAM read 102, FW stage 104, LOAD_IP_FW 105, register write 108, VRAM write 109), so **no kernel change is
needed to try the VCN**. `plan` prints the start sequence without opening IOKit; `status` only reads; `load`
stages `vcn_4_0_2.bin` and hands it to the PSP as type 13 and prints the address it answers with; `boot`
refuses unless the VRAM windows read zero, prepares the shared page the way `vcn_v4_0_3_fw_shared_init`
leaves it (`UNIFIED_QUEUE`, `sq.is_enabled = 1`), and runs the start plan; `ringtest` is Linux's
`amdgpu_vcn_enc_ring_test_ring` (one `END`, then the read pointer must move); `stop` runs the stop plan.
Every write is checked against its read-back and a plan halts at the first failing step. The tool adopts no
queue, submits no indirect buffer, rings no doorbell and spawns nothing; `tests/test_phx_vcn40_tool.py`
compiles it and holds it to that.

The VRAM windows sit at +0x0C400000 (stack), +0x0C420000 (context), +0x0C4A0000 (shared), +0x0C4A1000
(ring, 1024 dwords): above the PSP's TMR [0x8000000, 0xC000000), inside the 256 MiB BAR0 aperture, and
outside the UMA pool RADV and Metal use (from +0x10000000). `boot` still checks the region reads zero.

**Firmware.** linux-firmware `amdgpu/vcn_4_0_2.bin`, sha256
`5633a5212d41e1f3932c1e7e630b1f2c8c4d27bc53ce8149c3be75d1d832053c`, under `LICENSES/amdgpu` (the
repository carries it as `LICENSES/amdgpu.txt`). Common header v1.0, IP 4.0, version `0x09118037`
(ENC 1.24, DEC 9, revision 55), payload 403600 bytes at 0x100; the payload's CRC-32 matches the header's
field. The Linux dmesg of this GPU (`hardware/dumps/firebat_u6c/linux_amdgpu_trace/dmesg_init.txt`) shows
the same ENC 1.24 / DEC 9 at revision 34 — an older firmware build of the same major versions.

**Not done on the hardware.** No VCN register has been read or written, no firmware has been loaded, no
command submitted: everything above is source and CPU-test evidence. The authorization in
`AGENTS.md` for an isolated manual candidate applies after review of firmware provenance, the
startup/queue/completion path, resource lifetime, candidate admission and rollback; this step closes the
firmware-provenance and startup-sequence parts of that review and none of the others. In particular the
completion path is still a polling read pointer with no interrupt, there is no VM flush, no
decoded-surface ownership and no provider, and `PhxBringup` still owns no VCN queue — `vcnboot` is a
bring-up instrument, not the queue owner RADV would need.

**Proposed first hardware step, in this order and each one stopping on a surprise:**
1. `vcnboot status` — read-only. Tells whether the VCN registers answer at all before anything is powered.
2. `vcnboot load` — the PSP places the firmware; the answer must be a TMR address, status 0.
3. `vcnboot boot` — the VCPU must report up within 1 s. If not, `stop` and the result stands as recorded.
4. `vcnboot ringtest`, then `vcnboot stop`.
A passing ringtest is the first measured decode-hardware evidence on this platform and nothing more: it is
not a decode, not a Vulkan Video queue and not VideoToolbox acceleration.

## What was measured on the target Mac, November 28, 2026

Hardware steps were run only after the user's explicit approval for each one. `load` was approved and run;
`boot`, `ringtest` and `stop` were not.

Measured through the kext's read paths (`vcnboot status`, `vcnboot peek`, and the existing `phxctl` SMU query):

| Observation | Value |
|---|---|
| PSP `LOAD_IP_FW`, type VCN (13), payload 403600 bytes (CRC-32 equal to the header) | status `0x00000000`, 67 ms, `fw_addr 0x8008a10000` |
| Staged payload in VRAM at `+0x4900000` | the payload signature is there |
| 14 VCN registers (both segments, PGFSM config/status, power status, JPEG power status) | every one `0xffffffff`, before and after the load |
| Non-VCN controls through the same read path | sane: GOLDEN_TSC counting, `GRBM_STATUS 0xa800302c`, SMU reply `0x1` |
| SMU `GetEnabledSmuFeatures` on this Mac | `lo 0xf3fff7ff`, `hi 0x07a5f3f3` |
| Same query in the Linux ftrace of the same APU, just before its first VCN access | `lo 0xf3fff7fd`, `hi 0x07a5f3f3` |

What the Linux ftrace in `hardware/dumps/firebat_u6c` shows: the driver's first access to the VCN is a read of
`UVD_POWER_STATUS` (dword `0x7e02`) that returns `0x101`, before any write to a VCN register and with no VCN power
message to the SMU (as far as this trace shows — see the next section: it does not show SMU messages). The same
dword on this Mac reads `0xffffffff`.

Ruled out by these measurements, not by reasoning:

- The register address: the Linux driver uses the same dword indexes.
- A broken read path: other blocks answer through it.
- A missing SMU feature: the enabled-feature bits are identical, except two that are set here and not there.
- A wrong staging address or a TMR mismatch: the payload is where the tool put it, and `fw_addr` lies inside the
  64 MiB TMR `bringup5.sh` set up.

Not known. The whole VCN MMIO domain answers all-ones, including registers that are readable while the block
sleeps under DPG. The PSP reporting success does not show that the VCPU is running. The load was done while
the desktop was already up, after RLC autoload; the Linux driver loads VCN in the same order. The Linux ftrace
firmware is revision 34 (`0x09118022`), the loaded one revision 55 (`0x09118037`). None of this separates a block
that is held off by hardware from one that the PSP has not actually been given.

Corrections to earlier notes in this file: `0x0DE3` is the kext's read-back barrier register, not `GRBM_STATUS
(`0x2004` here). BAR5 is 512 KiB on this APU, so the VCN cannot be reached at `0x7e00 + 0x1e000`; only the
`0x7e00..0x8521` range the Linux driver uses is reachable.

Next: nothing further is run on the hardware until the cause of the all-ones reads is found by reading, or the
user approves a specific next step. `boot` would write to registers that currently cannot be read back.

## Why the VCN reads all ones: it is power-gated by default, November 28

Found by reading the Linux source, not by measuring. `smu_v13_0_4_ppsmc.h` says of message `0x07`:
`PPSMC_MSG_PowerUpVcn — Power up VCN; VCN is power gated by default`. The Linux driver sends it in
`smu_hw_init()` (`amdgpu_smu.c`), on the APU path and unconditionally:

```c
if (smu->is_apu) {
    ret = smu_set_gfx_imu_enable(smu);              /* EnableGfxImu, 0x16 */
    for (i = 0; i < adev->vcn.num_vcn_inst; i++)
        smu_dpm_set_vcn_enable(smu, true, i);       /* PowerUpVcn, 0x07, arg = instance << 16 */
    smu_dpm_set_jpeg_enable(smu, true);             /* PowerUpJpeg, 0x22 */
    ...
}
```

so it is the line after the `EnableGfxImu` this Mac's boot already sends. `tools/phxctl/bringup5.sh` sends
`0x03, 0x02, 0x16` "in the Linux order" and stops there; `0x07` and `0x22` never went out. (The same message is
also sent from `smu_set_default_dpm_table()` when `pg_flags` has `AMD_PG_SUPPORT_VCN`; the APU path above does not
depend on that.) The SMU firmware's own enabled-feature mask, measured on this Mac earlier today
(`lo 0xf3fff7ff`, `hi 0x07a5f3f3`), has bit 5 `VCN_DPM` and bit 27 `DS_VCN` set: the SMU counts VCN power as
something it gates. The earlier note that "the driver's first VCN access is a read of `UVD_POWER_STATUS` with no
VCN power message to the SMU" was read off the ftrace and is wrong about the cause: `regtrace_init.txt` records
`amdgpu_device_rreg/wreg` only, and the SMU messages and PSP commands do not go through those two functions, so
the power-up cannot be in it.

Nothing on this Mac ever sent that message. `PhxBringup`'s debug SMU selector (100) is an allow-list that did not
name `PowerUpVcn` (`0x07`) or `PowerDownVcn` (`0x06`), and `vcnboot` had no command that would. So the VCN MMIO
domain answering `0xffffffff`, every register of both segments, is what a block that was never powered reads like
through this path; the PSP reporting success for the firmware load does not power the block it was loaded for.
This accounts for the measurements above: the same dword indexes, the same enabled SMU feature bits, a working
read path, and a VCN that is off. It is an explanation that fits; it is not yet a measurement. The measurement
that would confirm it is one `PowerUpVcn` followed by `UVD_POWER_STATUS` reading `0x101`.

The build34 driver must stay the exact accepted baseline (`81f45aa2…`), so the kext change is a candidate and not
an edit: `tools/upstream34_layout/vcn_power.py` holds the deterministic transform of the baseline
`PhxBringup.cpp` and `PhxNativeABI.h` — two rows in the allow-list and the two message ids, nothing else — and
refuses any input that is not the baseline. `tests/test_upstream34_vcn_power.py` checks that the candidate is the
baseline plus exactly those four lines and reversible to it byte for byte, and compiles the real `doDbgSmu`
extracted from the candidate against a fake owner (ASan/UBSan): `0x06` and `0x07` reach `smuMessage()` with the
instance argument intact, every other id is refused before the mailbox as before, and the debug, privilege and
shape gates still come first. The baseline function, through the same fixture, refuses the two messages.

`vcnboot` gains `powerup` and `powerdown`, which send `PowerUpVcn` / `PowerDownVcn` (instance 0) and require the
SMU's `0x1`, then re-read the power registers and `UVD_STATUS`. `status` prints whether the VCN domain answers or
reads all ones. `boot` now refuses when the domain reads all ones, before it writes the shared page or any step
of the start plan: every step is verified by read-back and nothing can be read back from a block that is off.
Against the baseline kext the power commands report the kext's `NotPermitted` explicitly, so a closed allow-list
is not mistaken for a silent SMU. The tool's mailbox use is held to the two power messages by its test.

Not done on the hardware at that point: the candidate was not built, installed or loaded, no `PowerUpVcn` had been
sent, and no VCN register had been read with the block powered. The next section builds it; it is still not
installed or loaded. The candidate changes what the root-only, `phxdebug=1`
debug selector may ask the SMU; it changes nothing on the boot path, the GFX/compute queues or the desktop.

## The candidate is built; it is not installed, November 28

`tools/build34_vcn_power_candidate.py` builds two bundles through the unchanged `src/phxbringup/build.sh` and the
pinned MacKernelSDK (`3f750085…`), into an ignored `build/vcn-power-candidate-<date>-private` directory:

| | control | candidate |
|---|---|---|
| source | the baseline `81f45aa2…` | the same with `vcn_power.py`'s four lines |
| binary SHA-256 | `0414c22119bad9526a33ec97bb56b9e7a8fd26320976cf24e0cb541d0d882d10` | `a352ae4e2caf30cf4c118b4b0916cc527e3b459d6bedbbd47a729bb5626d88f8` |
| image UUID | `2d6c39b3-1a0c-3e7f-979a-2821456a53b3` | `72db7f39-b2ef-37df-9f83-4a0144d3961c` |
| kernel imports | 375 | 375, the same set |
| warnings | the 3 known `-Wshadow` | the same 3 |

The control is the accepted R1b image byte for byte (`0414c221…` is the `restore_binary_sha256` of the map-observer
installation record), which is what makes the candidate meaningful: the toolchain, the SDK and the recipe still
produce the image this Mac boots, so every difference between the two is the four lines. Four separate runs gave the
same candidate hash.

The difference is accounted for down to the byte, and the tool refuses unless it is. The two images have the same
length; 80 bytes differ. One of them is in `__TEXT,__text`: inside `doDbgSmu` (`0x5c60..0x5d2c`, 204 bytes) the
compiler turned the allow-list switch into a 64-bit bitmap, `movabs $0x87fcc000e, %rcx` followed by a bit test of the
message id. In the candidate that immediate is `0x87fcc00ce`: bits 6 and 7 are set, no other bit changes. The
other 79 bytes are the image UUID and the ad-hoc code signature, which follow from that one byte. The bundle's
`Info.plist` and `CodeResources` are identical to the control's; the only bundle file that differs is the executable.

`tools/vcn_power_trial.py` installs and rolls back on the EFI, one reviewed step at a time, and does nothing else:
it starts no process, so it cannot mount the EFI, restart, load a kext or open the driver. `check` is read-only and
reports which image is installed and whether the bundle holds exactly the three reviewed files. `install` requires
the whole accepted R1b bundle to be installed and no backup to exist, copies the bundle to
`EFI/OC/PhxBringup-R1b-backup-<date>`, verifies that copy, then replaces the one executable through a written,
fsynced and renamed sibling and re-reads the result. `rollback` requires the candidate to be installed and the backup
to be the accepted image, and puts it back the same way. Each step checks the exact SHA-256 of what it touches and
refuses, writing nothing, on any surprise. `tests/test_build34_vcn_power_trial.py` runs the whole install and rollback
against a fake EFI in a temporary directory with the two real images, and every refusal path: a wrong candidate, an
unknown installed image, an extra file, a symlink, a corrupt backup, two backups.

The state of this Mac when this was written: the ESP (`disk0s1`, "NO NAME", FAT32) is not mounted, and
`/Volumes/EFI` is only an empty root-owned skeleton (`EFI/OC/Kexts/`, no `OpenCore.efi`), which the tool correctly
does not accept as the EFI. `check` therefore reports that no EFI is mounted. Nothing was mounted, written,
installed, loaded or restarted, and no SMU message was sent.

Installing the candidate replaces the kernel OpenCore injects at boot. That is a boot-chain change and needs its
own explicit authorization and a restart; the rollback above returns to the recorded R1b image. Once the candidate
is loaded, the first hardware step is one `vcnboot powerup`, then `vcnboot status`: `UVD_POWER_STATUS` reading
`0x101` would confirm the hypothesis; anything else refutes it and is worth recording.

## Validation and next gate

The plugin CPU tests cover AMD-only, exact opt-in, WindowServer exclusion, and
process-name handling; source checks verify the loader boundary and that the
bridge does not claim hardware acceleration. The Mesa patch test applies the
one-line source patch to the exact pinned `ac_video.c` input and compiles the
actual initialized capability-array declaration as a CPU-only check. These
tests do not load a provider, initialize Vulkan, submit GPU work, or test a
VideoToolbox session. `test_rdna3_vcn_firmware` exercises synthetic valid and
malformed container headers only; it does not consume a real firmware image.
`test_phx_vcn_queue` exercises the standalone CPU IB/fence, register-write,
`REG_WAIT` and MMHUB VM-flush-core encoders and shared-structure layout only;
it does not flush a VM, adopt or submit a queue, or execute GPU work.

The next implementation gate is a reviewed Darwin VCN route: connect the
exactly identified firmware through a provenance-reviewed load path, implement
VCN-specific unified-queue startup/submission/completion, and prove
synchronization plus decoded-surface/DPB ownership. Separately obtain provider
source and complete license/build provenance (or implement an independently
auditable VideoToolbox provider against the exact RADV runtime), then confirm
codec/profile support and the output-buffer contract. An isolated build34 VCN
candidate installation/load and finite GPU decode validation have since been
explicitly authorized in `AGENTS.md`; that authorization does not make
the current incomplete path deployable, authorize automatic deployment, or
count as decode evidence. No candidate has been installed or VCN decode task
submitted in this step.

## Candidate admission and rollback

The VCN authorization permits an isolated manual candidate only after all of
the following gates are reviewed: exact `vcn_4_0_2.bin` source/license/hash and
header/CRC validation; Darwin VCN startup, queue/ring mapping, GMC VM flush,
doorbell, interrupt and fence retirement; IB synchronization and decoded
surface/DPB ownership; a provider with auditable source/license/build
provenance; exact build34 source identity and admission checks; and a bounded
rollback plan. The current implementation has not passed these gates. No
candidate should be built for installation, installed, loaded or submitted to
the GPU until then. Any future trial must preserve the known working EFI and
all existing boot/runtime inputs, change only the isolated build34 VCN
candidate, record candidate hashes and OS build, perform finite codec/output
validation, and remove that candidate to return to the recorded pre-trial
driver baseline on a failed admission or runtime check. Automatic deployment,
build41/build42 and unreviewed firmware/provider binaries remain out of scope.

## The hardware-independent decode session layer, November 28

With the VCN still power-gated (the candidate that sends `PowerUpVcn` is built
but not installed), the part of decode that needs no device was done first:
the RDECODE messages and the unified-queue decode IBs of one H.264/HEVC
session. Mesa is the only source. Nothing in this step reads or writes a
register, allocates a GPU buffer, submits an IB or touches the kext; the
baseline `PhxBringup.cpp` hash is unchanged.

`src/amd/phx_vcn_msg.h` transcribes the messages of Mesa
`src/amd/common/ac_vcn_dec.h` and the three decode-engine constants of
`ac_vcn.h`: the engine-info package, the decode-buffer IB package, the message
envelope, the create/decode/dynamic-DPB messages, the H.264 and HEVC messages,
the IT scaling tables and the feedback header. It was produced mechanically
from the Mesa text, not typed. `tests/phx_vcn_msg_mesa.h` keeps the Mesa C
structs verbatim and `test_phx_vcn_msg` compiles them beside the C++ ones:
40 constants, 14 struct sizes and 259 field offsets and array extents must
agree (314 checks).

`src/vcn/phx_vcn_session.{h,cpp}` builds the commands the way
`vcn_build_create_cmd` and `vcn_build_decode_cmd` do for
`AMD_IP_VCN_UNIFIED`, `AC_VIDEO_DEC_TIER2`, unprotected content and no
feedback buffer (Mesa allocates one only for VCN < 4.0.0, so completion is the
ring fence, not a feedback buffer). Everything that needs the device is behind
a `Transport` (allocate/release, flush, submit, isComplete, clock); the session
layer is: the sizing (`calc_ctx_size_avc/hevc`, `get_embedded_size`), the two
IB builders, and a small state machine (`open`, `submitCreate`, `decode`,
`close`) with a real monotonic wait budget and sticky device faults.

What is deliberately NOT reproduced: the non-unified register kick, the
address library's surface layout (the caller supplies pitch/height/sizes),
bitstream parsing, and a destroy message (Mesa never sets `build_destroy_cmd`
for the unified queue; radv skips it). A context size that would wrap in
Mesa's `unsigned` arithmetic is refused instead.

`test_phx_vcn_session` runs the layer on a fake transport with a deterministic
clock under ASan/UBSan and compares the create IB dword by dword and the
decode IB and embedded buffer field by field with Mesa's code. Of 32
deliberate defects, 31 are detected; the one survivor moves the `send_cmd`
calls, which is equivalent on the unified queue because each only writes its
own flag and address. The tests found five real defects while the layer was
written: the session-context address was written with its halves reversed
(`rvcn_decode_buffer_t` is the one pair stored `hi` then `lo`), a misuse error
faulted a healthy session, `releaseAll` never released, an allocation failure
was sticky, and a missing function body. Two further mutations exposed weak
tests rather than weak code: addresses whose low halves were all zero and a
geometry where the 256-byte alignment happened to be the identity.

The untracked drafts carried over from `main` (`phx_vcn402*.h`,
`phx_vcn_client.*`, the H.264/HEVC parsers) were compared with Mesa and found
to disagree on the core constants: `RADEON_VCN_ENGINE_INFO` `0x1` against
`0x30000001`, decode engine `0` against `3`, create/decode message ids, the
HEVC and dynamic-DPB ids, an invented IB header with a checksum where Mesa has
two 16-byte packages and none, `index[8]` against `index[1]`. They are not
used. They were moved out of the source tree to
`build/main-branch-vcn-drafts-20261128/` unmodified; the bitstream readers
there are a reasonable starting point for the parser step, their message
definitions are not.

Still open, none of it hardware evidence: a bitstream parser that fills the
real `MessageAvc`/`MessageHevc` and IT tables (including the
`gaps_in_frame_num` and extension-support bits and `mbaff` from the picture,
not the SPS), surface layout from the address library, a real `Transport`
over the kext's queue, DPB ownership and reference management, and every
hardware gate above. No VCN decode has run.

## The H.264 bitstream parser, November 29

`src/vcn/phx_bitstream.h` is the bit reader the parsers share: `ue`/`se`,
a sticky overflow flag, RBSP unescaping, `rbsp_trailing_bits`, and Annex-B and
length-prefixed NAL splitting. `src/vcn/phx_h264_parser.{h,cpp}` reads
parameter sets, slice headers and access-unit boundaries (ISO/IEC 14496-10
7.3.2.1, 7.3.2.2, 7.3.3, 7.4.1.2.4), derives the POC (8.2.1.1) and keeps the
decoded-picture buffer with the sliding window (8.2.5.3). The output model is
the Vulkan video one that radv's `get_h264_param` consumes, so the field names
can be read side by side with `vulkan_video_codec_h264std.h`. Only headers are
read; macroblock data is never touched. The layer is pure CPU and does not go
near the device or the kext.

A picture is completed by the first slice of the next one (`parseNal`) or by
`flush()`. Each picture carries the reference slots of the DPB as it was
before the picture was inserted, which is what radv passes as
`pReferenceSlots`. An IDR empties the DPB first, so its own list is empty.

Refused at the slice that needs it, rather than mis-decoded: FMO, field-coded
and MBAFF pictures, POC types 1 and 2, 4:2:2 and 4:4:4, `gaps_in_frame_num`,
weighted prediction, long-term references and MMCO. Only the sliding window is
implemented. This is the same subset radv can send: it never fills
`num_slice_groups_minus1` or `pic_init_qs_minus26`. The VUI and HRD
parameters are walked to find the end of the SPS and then dropped.

The reference is an independent Python reader written from the spec, not from
the C++, run over a real stream: adafruit/pi_hello_video `hello_video/test.h264`
(31,008,729 bytes, 1920x1080, Main profile level 4.1; 3242 NAL units, 360
pictures = 15 IDR + 180 P + 165 B, 8 slices each, POC type 0 with a wrap in the
second half, sliding window of 2). The sample is not in the repository.
`PHX_H264_SAMPLE=<path> ./build/tests/test_phx_h264_parser` parses all of it
under ASan/UBSan and compares every picture's type, `frame_num`,
`pic_order_cnt_lsb`, POC, slice count and reference set against
`tests/phx_h264_sample_trace.h`, which the Python reader generates. Without
the variable the comparison is skipped with a message; the embedded SPS, PPS
and synthetic streams still run.

The synthetic streams are written by a bit writer in the test, in syntax
order, for what the real stream does not contain: B pictures that are
references, POC wrap in both directions and exactly at half the range,
`frame_num` wrap, `delta_pic_order_cnt_bottom`, multi-slice pictures with
slice types 5..9, SP and SI, reference-list modification commands, a second
IDR, every VUI branch alone and together, and each refused feature. The
writer applies emulation prevention itself, so every synthetic NAL round-trips
through the unescaping.

Evidence this is worth: the tests and the real stream found seven real defects
while the layer was written (below), and all 54 deliberate defects of a
mutation run are killed, after tests were added for the five that survived the
first run.

The defects the tests found:

- `parseSliceHeader` built a fresh header and lost the NAL type and
  `nal_ref_idc` the caller had filled in, so every IDR was read as a
  non-IDR slice.
- `parseNal` returned the default `ok = false` on its success path; only the
  path that completed a picture ever set it.
- A picture's reference list was collected before the IDR emptied the DPB, so
  an IDR was handed a list of pictures it must not reference.
- `parseAnnexB`/`parseLengthPrefixed` did not flush, so the last picture of a
  buffer was never returned while the comment said it was.
- The SPS stopped before the VUI, so any SPS with `vui_parameters_present_flag`
  (the real stream's) could not reach its stop bit.
- Neither parameter set checked `rbsp_trailing_bits`, so a set truncated right
  after its last field was accepted as valid.
- In the bit reader: `ue()` on an empty or all-zero input did not set overflow;
  unescaping used a run-of-zeros counter and removed a data `0x03` in
  `00 00 03 03`; Annex-B splitting dropped the last NAL unit of a buffer.

Still open, none of it hardware evidence: mapping these structures onto
`StdVideoH264*`/`StdVideoDecodeH264*` and the VCN message, reference list
construction (`RefPicList0/1` from the modification commands), output order
and slot release, the HEVC parser, surface layout, a real `Transport` over the
kext's queue, and every hardware gate above. Entropy decoding (CAVLC, CABAC)
is the VCN's and is not parsed here. No VCN decode has run.

## End-to-end H.264-to-VCN pipeline and unified-ring transport, November 29

This step connects the H.264 parser (`src/vcn/phx_h264_parser.{h,cpp}`), the
VCN 4.0.x decode session layer (`src/vcn/phx_vcn_session.{h,cpp}`), and the
unified-queue ring packet encoder (`src/phxbringup/PhxVcnQueue.h`) into one
hardware-independent decode pipeline. Everything remains pure CPU over
abstract device interfaces; no kext file, baseline hash, EFI image, register,
or GPU queue is touched.

Three new modules close the gap between bitstream parsing and unified-ring
submission:

- `src/vcn/phx_h264_vcn.{h,cpp}` translates a completed `H264Picture` into
  `phx_vcn_msg::MessageAvc` and raster-order `phx_vcn_msg::AvcIts` matching
  Mesa `radv_video.c` (`get_h264_param`, `update_h264_scaling`) and
  `ac_vcn_dec.c` (`build_avc_msg`, TIER2), computes the ISO/IEC 14496-10
  7.4.2.1.1 4:2:0 display crop rectangle, and lays out 256-byte-pitch linear
  NV12 surfaces (`ADDR_SW_LINEAR`, 32-row VCN 4.0.2 DPB alignment).
- `src/vcn/phx_h264_decoder.{h,cpp}` drives an H.264 byte stream (Annex-B or
  length-prefixed AVCC) through `H264Parser`, buffers each access unit's slice
  NALs with 4-byte Annex-B start codes, lazily allocates linear NV12 DPB slot
  buffers, submits through `DecodeSession`, and outputs display-ordered frames
  by POC with IDR epoch draining and caller slot-release protection (`-EBUSY`
  when a slot is still queued or held by the caller).
- `src/vcn/phx_vcn_ring_transport.{h,cpp}` implements `phx_vcn::Transport`
  over `PhxVcnQueue.h`'s `place_unified_submission`, staging each IB into GPU
  memory, emitting `IB + FENCE + TRAP + END + 64-dw NOP` alignment packets,
  tracking ring wrap and monotonic 32-bit fence retirement, and retaining all
  buffers on timeout or device fault to avoid DMA use-after-free.

Six real defects in the existing CPU layers were found and fixed while wiring
the pipeline against Mesa `ac_vcn_dec.c` and ISO/IEC 14496-10:

- `phx_vcn_session.cpp` indexed TIER2 `dpbAddrLo/Hi` by DPB slot ID instead of
  the matching position `j` in `MessageAvc::refFrameList` /
  `MessageHevc::refPicList` (Mesa `ac_vcn_dec.c` lines 2052-2063), and did not
  reject missing or undeclared reference surfaces.
- `phx_vcn_session.cpp` left `MessageDynamicDpb::dpbChromaAlignedHeight` zero
  (`Surface` lacked `chromaAlignedHeight`; Mesa sets it from plane 1's aligned
  height).
- `DecodeSession::decode()` overwrote the single shared `embedded_` buffer
  without first waiting for `submitCreate()`'s Create IB to retire, creating a
  real DMA race against the asynchronous Create submission.
- `phx_h264_parser.cpp` stored raster-order ISO default scaling matrices
  (`kDefault4x4*`, `kDefault8x8*`) alongside zigzag-order transmitted lists.
- `phx_h264_parser.cpp` placed 8x8 Inter Y at `scalingList8x8[3]` instead of
  Table 7-2 / Vulkan index `scalingList8x8[1]`.
- `phx_h264_parser.cpp` recorded 8x8 scaling-list presence at `present[st.list]`
  instead of `present[k]`, clobbering 4x4 presence flags.

Validation (ASan/UBSan, `-Wall -Wextra -Werror`):

- `test_phx_h264_parser` adds scaling-list and `releaseSlot()` regression tests.
- `test_phx_vcn_session` verifies TIER2 `refFrameList` index mapping,
  `dpbChromaAlignedHeight`, reference mismatch refusals, and Create-before-
  Decode `embedded_` retirement ordering.
- `test_phx_h264_vcn` verifies crop rects, linear NV12 geometry, zigzag->raster
  scaling-list derivation, and every `MessageAvc`/`AvcIts` field.
- `test_phx_h264_pipeline` runs 41-frame multi-slice/multi-GOP B-frame streams
  and AVCC streams end to end through `H264Decoder` -> `DecodeSession` ->
  `UnifiedRingTransport` -> a fake VCN ring device that decodes every ring
  packet, inspects GPU VA-referenced IBs/messages/DPB addresses/bitstreams,
  exercises ring wrap, `-EBUSY` slot protection, Create/Decode timeouts,
  `writeWptr` failures, bogus fence values, and verifies zero leaked buffers on
  clean close.

Still open, none of it hardware evidence: installing and testing the built
`vcn_power` kext candidate (requires explicit owner authorization and restart),
verifying `PowerUpVcn` + `boot` + `ringtest` on the live VCN 4.0.2 block, a
real `RingDevice` backed by an adopted kernel VCN queue + GMC VM flush +
interrupts, tiled surface layout (addrlib), HEVC parser, and a provenance-
reviewed VideoToolbox provider. No VCN hardware decode has run.

## End-to-end HEVC (H.265) CPU pipeline (8-bit Main & 10-bit Main10), November 29

Extends the hardware-independent VCN 4.0.2 decode stack with full HEVC
(ITU-T H.265) parsing, VCN message translation, 8/10-bit session sizing, and
end-to-end decoding over `DecodeSession` and `UnifiedRingTransport`. Everything
remains pure CPU; no kext, EFI image, register, or live GPU queue is touched.

- `src/vcn/phx_vcn_session.{h,cpp}` adds `SessionParams::maxBitDepth` (default
  `8`) and implements Mesa `calc_ctx_size_hevc()`'s 10-bit 64x64-CTB context
  buffer sizing alongside the existing 8-bit formula.
- `src/vcn/phx_hevc_parser.{h,cpp}` parses 2-byte HEVC NAL headers, VPS, SPS
  (`profile_tier_level`, conformance window, `scaling_list_data`, up to 64
  `st_ref_pic_set` entries including inter-RPS prediction, long-term SPS refs,
  VUI/HRD skip), PPS (tiles up to 19x21, deblocking, scaling lists), and VCL
  slice segment headers (independent + dependent multi-slice), derives POC
  (H.265 8.3.1), evaluates short-term and long-term RPS (`RefPicSetStCurrBefore`,
  `RefPicSetStCurrAfter`, `RefPicSetLtCurr`, inline `st_rps_bits`,
  `num_delta_pocs_of_ref_rps_idx`), and manages 16 DPB slots with `outputDone`
  and reference-lifetime tracking (`releaseSlot()`).
- `src/vcn/phx_hevc_vcn.{h,cpp}` computes 4:2:0 conformance crop rectangles,
  VCN 4.0.2 DPB alignment (`32` for 8-bit Main, `64` for 10-bit Main10),
  256-byte-pitch linear P010 surfaces, HEVC scaling lists (PPS > SPS > H.265
  defaults), and `buildHevcMessage()` populating `MessageHevc` + `HevcIts`
  matching Mesa `radv_video.c` (`get_h265_param`) and `ac_vcn_dec.c`
  (`build_hevc_msg`, P010 MSB mode or NV12 `RDECODE_DITHERING_RANDOM = 5`).
- `src/vcn/phx_hevc_decoder.{h,cpp}` drives Annex-B and length-prefixed (hvcC)
  HEVC streams through `HevcParser` -> `phx_hevc_vcn` -> `DecodeSession`, with
  lazy NV12/P010 DPB slot allocation, POC display-order reordering, IRAP epoch
  draining, `-EBUSY` slot overwrite protection, and DMA-safe buffer retention
  on timeout/fault.

Validation (ASan/UBSan, `-Wall -Wextra -Werror`):

- `test_phx_hevc_parser` verifies VPS/SPS/PPS, explicit/copied/default scaling
  lists, inter-predicted SPS RPS, inline slice RPS, long-term RPS, multi-slice
  dependent segments, POC wrap, and sticky refusals (4:4:4 chroma, invalid
  `temporal_id_plus1`/`layer_id`, >19 tile columns).
- `test_phx_hevc_vcn` verifies conformance crop, linear P010 geometry, 8/10-bit
  `hwContextSize()` parity with Mesa, RPS slot-to-`refPicList` remapping,
  P010 vs 10-to-8 NV12 dithering flags, and invalid-input refusals.
- `test_phx_hevc_pipeline` runs 27-frame multi-GOP B-frame streams (8-bit
  Annex-B NV12, 10-bit hvcC P010, 10-bit Annex-B 10-to-8 NV12) end to end
  through `HevcDecoder` -> `DecodeSession` -> `UnifiedRingTransport` -> fake
  VCN unified ring, exercising ring wrap, incremental queue-mode slot release,
  `-EBUSY` slot protection, decode timeout buffer retention, and zero leaked
  buffers on clean close.

Still open, none of it hardware evidence: installing and testing the built
`vcn_power` kext candidate (requires explicit owner authorization and restart),
verifying `PowerUpVcn` + `boot` + `ringtest` on the live VCN 4.0.2 block, a
real `RingDevice` backed by an adopted kernel VCN queue + GMC VM flush +
interrupts, tiled surface layout (addrlib), and a provenance-reviewed
VideoToolbox provider. No VCN hardware decode has run.

## Unified VideoDecoder facade, external-ring MMHUB VM-flush & VramRingDevice, November 29

Closes the remaining hardware-independent gap between the H.264/HEVC decoders
and VCN 4.0.2 VRAM/MMIO bring-up primitives (`vcnboot.cpp` + `phx_vcn40.h`),
still pure CPU with zero kext, EFI, register, or live GPU changes.

- `src/vcn/phx_vcn_ring_transport.{h,cpp}` extends `UnifiedRingTransport` with
  pre-initialized external ring attachment (`Config::externalRing` +
  `initialWptrDw`/`initialRptrDw`, for rings already brought up by `vcnboot` or
  an adopted kernel queue) and optional 24-dword MMHUB VM-flush core sequence
  emission (`Config::vmFlush` + `invalidateVm()`), validated through
  `PhxVcnQueue.h`'s `encode_mmhub_vm_flush_core_sequence`.
- `src/vcn/phx_vcn_vram_device.{h,cpp}` implements `VramRingDevice` over an
  abstract `VramBackend` (`readVramDwords`/`writeVramDwords` in <=256-dword
  chunks matching `SEL_DBG_VRAM_READ`, `flushHdp`, `readReg32`/`writeReg32` for
  `UVD_RB_WPTR`/`UVD_RB_RPTR`, and monotonic clock), with a coalescing 256B/
  4KiB-aligned VRAM free-list arena, zero-on-alloc VRAM staging, and
  `readBackBuffer()` for reading decoded output planes back from VRAM.
- `src/vcn/phx_video_decoder.{h,cpp}` provides a codec-agnostic `VideoDecoder`
  facade unifying `H264Decoder` and `HevcDecoder` behind one API (`Codec`,
  `PixelFormat::Nv12`/`P010`, Annex-B and length-prefixed input, callback and
  pull-queue modes).

Validation (ASan/UBSan, `-Wall -Wextra -Werror`):

- `test_phx_vcn_vram_device` verifies VRAM arena allocation/coalescing/overlap
  refusal, `readBackBuffer()`, I/O error propagation, external-ring attachment
  starting at a non-zero ring pointer (post-`ringtest`), initial and
  post-`invalidateVm()` 24-dword MMHUB VM-flush packets, HDP flushes before
  every `UVD_RB_WPTR` write, and sequential H.264 (NV12) + HEVC Main10 (P010)
  decoding through `VideoDecoder` -> `DecodeSession` -> `UnifiedRingTransport`
  -> `VramRingDevice` -> simulated VCN 4.0.2 VRAM + MMIO registers with zero
  leaked allocations on clean close.

Still open, none of it hardware evidence: installing and testing the built
`vcn_power` kext candidate (requires explicit owner authorization and restart),
verifying `PowerUpVcn` + `boot` + `ringtest` on the live VCN 4.0.2 block,
wiring a live `VramBackend` or adopted kernel VCN queue (with verified MMHUB
VMID page-table setup), tiled surface layout (addrlib), and a
provenance-reviewed VideoToolbox provider. No VCN hardware decode has run.

## Dual-mode VCN decode harness (`vcndecode`), November 29

Adds `tools/phxctl/vcndecode.cpp` (`make build/vcndecode`), a dual-mode
simulated and live PhxBringup VCN 4.0.2 decode CLI bridging `VideoDecoder`,
`DecodeSession`, `UnifiedRingTransport` (with VCN 4.0 IB signature header
enabled by default and VMID 0 linear MC bring-up), and `VramRingDevice`:

- `DecodedFrame::bufferHandle` is populated by `H264Decoder` and `HevcDecoder`
  so callers can read decoded NV12/P010 planes back from VRAM via
  `VramRingDevice::readBackBuffer()`.
- `--dry-run` (default) executes against a pure-CPU simulated VCN 4.0.2
  VRAM/MMIO backend using either built-in 4-frame Annex-B self-test streams
  (H.264 320x240 IDR+P+B+P or HEVC Main10 320x256->320x240 IDR+P+B+P) or an
  external `--input <path>` Annex-B file, verifying IB signature checksums,
  reordered display output, per-plane FNV-1a hashes, and optional cropped
  NV12/P010 raw dump (`--out-yuv`).
- `--probe-live` opens `PhxBringup` read-only and reports FB MC/BAR0 geometry,
  `phx-hdp-flush-dword`, `UVD_POWER_STATUS`, `UVD_STATUS`, `VCN_RB_ENABLE`,
  `UVD_RB_BASE/SIZE/RPTR/WPTR`, and head/tail zero checks on the default
  decode VRAM arena (`+0x0C500000`, 32 MiB inside BAR0 above `vcnboot`'s
  windows). Writes nothing to registers or VRAM.
- `--live` requires `phxdebug=1`, a powered and booted VCN, an enabled idle
  ring matching `vcnboot`'s `+0x0C4A1000` (1024-dw) layout, and an all-zero
  VRAM arena (unless `--skip-zero-check` is explicitly passed). It uses only
  PhxBringup's existing selectors (`HELLO` 0, `READREGS` 2, `DBG_VRAM_READ`
  102, `DBG_WRITE_REG` 108, `DBG_VRAM_WRITE` 109) and performs HDP flushes
  before publishing `UVD_RB_WPTR`; it touches no SMU, PSP, queue adoption, or
  doorbell selector.

Validation (`tests/test_phx_vcndecode_tool.py`, ASan/UBSan, `-Wall -Wextra
-Werror`): compiles `vcndecode`, checks selector/safety discipline, verifies
H.264 NV12 and HEVC Main10 P010/NV12 dry-run decoding, POC reordering,
`--low-latency`, `--no-signature`, `--max-frames`, exact cropped `--out-yuv`
byte sizes, and invalid CLI refusals. No live VCN hardware decode has run.

## UMA+Telemetry+VCN-Power candidate for the live Mac, November 29

Inspection of the running Mac (`kextstat` + `ioreg -c PhxBringup`) showed the
booted driver is the build34 **4 GiB UMA + GPU telemetry** image
(`UUID EB0D3DEE-DFF8-3262-8A13-E96EC0A59370`, not the earlier bare R1b image).
`tools/build34_uma_stage.py` now supports `--with-vcn-power`, composing
`tools/upstream34_layout/vcn_power.py`'s two `doDbgSmu` allow-list entries
(`PowerDownVcn 0x06`, `PowerUpVcn 0x07`) onto the UMA+Telemetry staged source
without altering `src/phxbringup/PhxBringup.cpp`.

Private rebuild verification with the pinned MacKernelSDK:

- Control (`uma-control-20261129-110605-private`): reproduces the exact running
  image (`UUID EB0D3DEE-DFF8-3262-8A13-E96EC0A59370`,
  SHA-256 `46c64e822ed536af58c37028c251dfda82eab86519de9cc2fc51606d946e9e97`,
  380 imports).
- Candidate (`uma-vcn-power-candidate-20261129-110605-private`):
  `UUID 9A5954A6-46FA-34E3-A2EC-4A6A51C8CC44`,
  SHA-256 `eab439dd6fa0ff9d021354ab3bcbbef6853dfd58f895d6157f687c474dd17bb4`,
  identical 380 imports, identical `Info.plist` and `CodeResources`, strict
  ad-hoc codesign valid, and a **1-byte** `__TEXT,__text` delta at `0x93f9`
  inside `IOAccelPhxNativeClient::doDbgSmu` (`movabsq $0x87fcc000e` ->
  `$0x87fcc00ce`, adding only SMU IDs `0x06` and `0x07`).
- `tools/vcn_uma_power_trial.py` (tested by
  `tests/test_build34_vcn_uma_power_trial.py`) provides subprocess-free,
  SHA-256-pinned `check` / `install` (with full EFI backup) / `rollback` for
  this UMA+Telemetry pair without touching `tools/vcn_power_trial.py`.

## Live VCN 4.0.2 Hardware Bring-Up and Bit-Exact Decode, November 29

Installed the `UMA+Telemetry+VCN-Power` `PhxBringup.kext` candidate
(`UUID 9A5954A6-46FA-34E3-A2EC-4A6A51C8CC44`, SHA-256
`eab439dd6fa0ff9d021354ab3bcbbef6853dfd58f895d6157f687c474dd17bb4`) to EFI
with a full backup of `EB0D3DEE-...` and rebooted macOS 26.7.2 (`25G332`) on
AMD Radeon 780M (`gfx1103`). Post-reboot state verified clean (`debug.phx_uma_vram=2`,
`debug.phx_gpu_ts=1`, `debug.phxfb_zerocopy=1`, `debug.phx_uma_vram_faults=0`,
`debug.phx_hang_kills=0`, `debug.phxfb_zc_faults=0`).

Live hardware bring-up findings and protocol fixes verified on real silicon:

1. **SMU Power-Up (`vcnboot powerup`)**: `PowerUpVcn (0x07)` succeeds
   (`reply 0x1`), bringing `UVD_POWER_STATUS` from `0xffffffff` to `0x00000001`
   (`UVD_PGFSM_STATUS = 0x2aaaaaaa`).
2. **PSP Firmware Load (`vcnboot load vcn_4_0_2.bin`)**: `LOAD_IP_FW` succeeds
   (`status 0x00000000`, `~65 ms`, `fw_addr = 0x8008a10000`).
3. **PSP Indirect DPG SRAM Boot (`vcnboot boot-dpg --zero-windows`)**:
   Direct MMIO to `CACHE0`/`CACHE1`/`UVD_VCPU_CNTL` is PSP security-locked on
   Phoenix VCN 4.0.2. Building the 31-pair DPG SRAM table (using dword-shifted
   `SOC15_DPG_MODE_OFFSET`) and submitting it via `GFX_FW_TYPE_VCN0_RAM (49)`
   succeeds (`status 0x00000000`, `~1 ms`), arms `UVD_POWER_STATUS = 0x00000105`,
   enables the unified queue (`VCN_RB_ENABLE__RB1_EN`, bit 2), and passes
   `vcnboot ringtest` (`rptr 0 -> 64`, clean modulo-1024 ring wraparound).
4. **GFX11 / VCN 4.0.2 Decode Surface Layout Fixes** (`src/vcn/phx_vcn_session.cpp`,
   `src/vcn/phx_h264_decoder.cpp`, `src/vcn/phx_hevc_decoder.cpp`):
   - Set `dbArrayMode` and `dtArrayMode` to `RDECODE_ARRAY_MODE_ADDRLIB_SEL_GFX11 (3)`.
   - Convert byte pitches to element pitches (`surf_pitch`) for VCN messages:
     NV12 luma `/1`, chroma `/2`; P010 luma `/2`, chroma `/4` across `dtPitch`,
     `dtUvPitch`, `dbPitch`, `dbPitchUv`, `dpbLumaPitch`, and `dpbChromaPitch`.
   - Allocate distinct DPB (`dpbCurr`/`dpbAddr`) and linear decode target
     (`kCmdDecodingTarget`) VRAM buffers per slot so VCN's internal tiled DPB
     reconstruction never overwrites the linear NV12/P010 output surface.

Live `vcndecode --live` hardware verification (compared byte-for-byte against
Apple `VTDecompressionSession` software decode of the identical bitstreams):

- **H.264 High 320x240 NV12 with B-frames (8 frames)**: `0 / 921,600` bytes
  differ (`PSNR = inf`, 100% bit-exact across all 8 display-reordered frames).
- **HEVC Main 320x240 NV12 with hierarchical B-frames (8 frames)**:
  `0 / 921,600` bytes differ (`PSNR = inf`, 100% bit-exact across all 8 frames).
- **HEVC Main10 320x240 10-bit P010 (4 frames)**: `0 / 921,600` bytes differ
  (`PSNR = inf`, 100% bit-exact 10-bit luma and chroma).
- **H.264 High 1280x720 HD NV12 with B-frames (4 frames)**:
  `0 / 5,529,600` bytes differ (`PSNR = inf`, 100% bit-exact 720p HD).
- **H.264 High 1920x1080 Full HD NV12 (4 frames)**:
  `0 / 12,441,600` bytes differ (`PSNR = inf`, 100% bit-exact 1080p).
- **HEVC Main 1920x1080 Full HD NV12 (4 frames)**:
  `0 / 12,441,600` bytes differ (`PSNR = inf`, 100% bit-exact 1080p).
- **HEVC Main 3840x2160 4K UHD NV12 (4 frames)**:
  `0 / 49,766,400` bytes differ (`PSNR = inf`, 100% bit-exact 4K UHD).

Memory pooling, multi-GOP slot reclamation, and live throughput benchmarks
(after adding target/DPB buffer free pools in `H264Decoder`/`HevcDecoder`,
callback-mode frame draining in `vcndecode`, and skipping redundant VRAM
zero-fills on video surface allocations while keeping session context zeroed):

- **HEVC Main 1080p 60-frame B-frame stream** (`--arena-mb 56 --no-readback`):
  60/60 frames decoded in `352 ms` (**170.5 fps**), ~4x full ring wraparound.
- **H.264 High 1080p 60-frame multi-GOP B-frame stream** (543 NALs, mid-stream
  IDR epoch reset, `--arena-mb 56 --no-readback`): 60/60 frames decoded in
  `711 ms` (**84.4 fps**), ~4x full ring wraparound.
- **HEVC Main 4K UHD (3840x2160) 4-frame stream** (`--arena-mb 56 --no-readback`):
  4/4 frames decoded in `171 ms` (**23.4 fps** including session create and
  dword-by-dword bitstream upload over `DBG_VRAM_WRITE`; with direct BAR0
  mapping or kernel BO submission, upload overhead drops out).
- Post-decode system state: `debug.phx_uma_vram_faults=0`,
  `debug.phx_hang_kills=0`, `debug.phxfb_zc_faults=0`, desktop unaffected.

Next milestones on top of this live-verified stack:

- Kernel VCN unified ring adoption / dedicated user-client queue submission so
  hardware decode runs without `phxdebug=1` register/VRAM debug selectors
  (with proper per-context MMHUB VMID page tables, zero-copy BO mapping, and
  fence/interrupt wait).
- VideoToolbox / FFmpeg / player integration path (direct NV12/P010 to
  Metal/IOSurface presentation).
