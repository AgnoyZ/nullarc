# Project instructions

@/Users/zhazhatao/.codex/RTK.md

## Live-Verified Baseline Rule (Primary)

- **Always develop on top of the currently live hardware-verified stack.** Every
  new driver patch, staged kext candidate, userspace tool, or hardware trial
  must compose cleanly on top of the exact stack currently running and verified
  on this machine—never regress to superseded pre-UMA or bare R1b images.
- Before building or staging a kernel candidate, verify the live running state
  (`kextstat`, `ioreg -rn PhxBringup`, `ioreg -rn PhxAccel`, `sysctl debug.phx*`)
  and ensure the staged **control** build byte-for-byte reproduces the live
  running binary before applying the isolated new delta.
- Keep `src/phxbringup/PhxBringup.cpp` baseline intact (`81f45aa2...`) unless
  explicitly instructed otherwise; compose incremental kernel features through
  reproducible staging scripts (such as `tools/build34_uma_stage.py`).
- Default branch is `upstream34/vram-layout-fix` (build34 identity/admission).
  Do not prepare or test withdrawn build41/build42.

## Current Live-Verified Stack (2026-11-29)

Verified on macOS 26.7.2 (`25G332`), AMD Radeon 780M (`gfx1103`):

- **`org.drip.PhxBringup` (1.0.0)** — Build34 **4 GiB UMA + GPU Telemetry + VCN SMU Power**
  - Live UUID: `9A5954A6-46FA-34E3-A2EC-4A6A51C8CC44`
  - SHA-256: `eab439dd6fa0ff9d021354ab3bcbbef6853dfd58f895d6157f687c474dd17bb4` (380 imports,
    1-byte `__text` delta over prior UMA+Telemetry baseline `EB0D3DEE-DFF8-3262-8A13-E96EC0A59370`)
  - Active sysctls/state: `debug.phx_uma_vram = 2` (3776 MiB high-UMA pool),
    `debug.phx_gpu_ts = 1`, `phx-debug = Yes`, `debug.phx_hang_kills = 0`
  - Reference: `docs/BUILD34-UMA-VRAM.md`, `tools/build34_uma_stage.py`
- **`com.luuumi.PhxAccel` (0.1)** — Build34 DCN 3.1.4 flat-page-table zero-copy
  + opt-in hardware cursor (`debug.phxfb_hwcursor = 0` by default)
  - Live UUID: `43D52C94-0A22-3F33-A99A-0B7A999BA110`
  - Reference: `docs/BUILD34-PRESENT-COPY.md`, `docs/BUILD34-HWCURSOR.md`
- **`NVMTLDriver.bundle`** — Metal over Vulkan (Mesa RADV) with async upload ring
  - Live UUID: `D41A9465-5446-3156-916C-C7CC41994EE5`

## Active Workstream: VCN 4.0.2 Hardware Video Decode

- Reference: `docs/BUILD34-VIDEO-DECODE.md`.
- Kernel staging composes onto the live UMA+Telemetry image via
  `tools/build34_uma_stage.py --with-vcn-power`, adding only SMU allow-list IDs
  `PowerDownVcn (0x06)` and `PowerUpVcn (0x07)` in `doDbgSmu` (1-byte `__text`
  delta vs. the prior live control `EB0D3DEE-DFF8-3262-8A13-E96EC0A59370`).
- Hardware trial installer/rollback: `tools/vcn_uma_power_trial.py` (SHA-256
  pinned, full EFI backup required before touching `OC/Kexts/PhxBringup.kext`).
- Userspace decode tools: `make build/vcnboot` (`tools/phxctl/vcnboot.cpp`) and
  `make build/vcndecode` (`tools/phxctl/vcndecode.cpp`, dual-mode `--dry-run`,
  `--probe-live`, `--live`).
- Live hardware status (verified 2026-11-29 on Radeon 780M VCN 4.0.2):
  SMU `powerup` -> PSP `load` -> PSP indirect DPG SRAM `boot-dpg` -> `ringtest`
  -> `vcndecode --live` achieves **100% bit-exact** hardware decode (0 differing
  bytes vs. VideoToolbox software decode) for H.264 High NV12 (320x240, 720p,
  1080p), HEVC Main NV12 (320x240, 1080p, 4K 3840x2160), and HEVC Main10
  10-bit P010, plus 60-frame 1080p B-frame live throughput of 170.5 fps (HEVC)
  and 84.4 fps (H.264) with zero GPU/UMA faults.

## Development, Testing & Safety Discipline

- Keep experiments isolated, change one variable per test, and always document
  and preserve exact rollback.
- Run focused unit/ASan/UBSan tests first (`make test` and targeted suites)
  before preparing any hardware candidate.
- Clearly distinguish CPU/dry-run validation from real GPU/VCN hardware
  execution; never claim hardware acceptance from offline tests alone.
- Do not auto-deploy kexts to EFI, reboot, alter Windows EFI, partition disks,
  reset NVRAM, change BIOS, or weaken OS security without explicit owner
  authorization.
- Keep docs concise and current with the live-verified baseline; remove
  obsolete one-off trial logs rather than accumulating dead references.

## Repository Hygiene, Licensing & Tooling

- Keep this repository public unless the owner requests otherwise. Never commit
  credentials, serials, UUIDs from personal machines, ROM values, raw
  IORegistry/ACPI/firmware dumps, diagnostic archives, photos, personal EFI
  configurations, or OS images.
- Keep `LICENSE` and `LICENSES/` intact. Upstream components keep their own
  licences (MIT/GPL-2.0 for `src/phxbringup` and `tools/phxctl`; PolyForm
  Noncommercial 1.0.0 for `src/phxaccel` and `src/nmplugin`). `patches/` is a
  historical record, not an apply list.
- Full-stack public binary uploads remain restricted; keep raw logs and local
  build artifacts ignored.
- Do not use Hindsight. Do not spawn subagents unless the user explicitly
  requests them.
