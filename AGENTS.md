# NullArc Contributor & Agent Baseline

## Primary Branch & Architecture

- **Default development branch:** `main` (`AgnoyZ/nullarc`, v0.4.0+ architecture).
  `upstream34/vram-layout-fix` is a legacy transition/reference branch, not the
  default.
- **Released default path (v0.14.0)** Metal apps / WindowServer -> `NVMTLDriver.bundle`
  (`libnvmtl_translate` AIR -> SPIR-V) -> Mesa RADV -> PhxBringup v2 / PhxAccel
  -> RDNA 3 `gfx1103` (Radeon 780M). VCN 4.0.2 video runs through
  `libphxvcnvt` / PhxBringup; strict AMFI stays enabled via `NMTrust.kext` +
  AuxKC `NMTrustList.kext`.
- **Source commits and live-verified build identities are tracked separately.**
  The repository records source and offline tests; deployment UUIDs, CDHashes,
  and local build evidence belong in release records, not pinned in
  `AGENTS.md`. Never assume the worktree matches the running stack: before any
  authorized hardware candidate, inspect the live state (`kextstat`,
  `ioreg -rn PhxBringup`, `ioreg -rn PhxAccel`, `sysctl debug.phx*`) and make
  the staged control reproduce the live binary byte-for-byte before applying
  an isolated delta.

## Independent Native Metal

Use the [architecture overview](README.md#independent-native-metal-target)
to distinguish the target from the released driver. Keep the independent path
off by default during development. Preserve the existing release path and its
safety interlocks. Reject unsupported operations explicitly in strict mode.

### Component boundaries

- `NVMTLDriver.bundle` implements Metal objects and validates API calls. Keep
  hardware packet generation and shader compilation behind separate interfaces.
- The compiler decodes AIR and lowers it through NIR and ACO to GFX11 ISA
  and reflection data. Standalone Mesa compiler components are allowed when
  their own dependencies pass the checks below.
- The runtime owns devices, queues and command buffer state. The resource
  manager validates handles and retains buffers, textures and heaps in flight.
- The command planner records immutable dispatch and draw operations. Validate
  resource ranges and pass order before emitting GFX11 PM4. Submission tracks
  completion per queue. A timeout alone cannot justify releasing GPU resources.
- Reuse the PhxBringup and PhxAccel interfaces. Keep VCN video, display and
  IOSurface ownership boundaries intact when changing the Metal runtime.

### Acceptance criteria

The full Native Metal driver must build and run with **zero dependency** on
`metal2vulkan`, Vulkan runtimes (including RADV and Turnip), and `libLLVM`.
Apply this requirement to every stage, including cold compilation and cache hits.

1. Audit build inputs, static archives, symbols, direct and transitive Mach-O
   dependencies, dynamic loads and fallback paths. Check the final bundle as
   well as individual libraries. Report remaining dependencies by component.
2. Verify the strict path with the excluded dependencies absent in an isolated
   environment. Never remove libraries from a running installation for a test.
   Include negative tests for unsupported inputs and unintended fallback.
3. Distinguish hand-authored bitcode from Apple-generated AIR. Report missing
   tools or inputs as unavailable. For corpus results, give the denominator,
   per-stage successes, rejections, timeouts and untested entries separately.
4. Record offline command preparation, hardware execution and client-visible
   results separately. Final acceptance requires the independent production
   path to produce correct compute readbacks and rendered pixels on hardware.
   Follow the hardware safety gate below before running any live test.

## Non-Negotiable Invariants

- **Build identity:** `kKextBuild` in `src/phxbringup/v2/PhxV2Tables.h` MUST
  remain `36`. Host startup contracts refuse build 37; never bump it for an
  isolated change. Never modify the legacy v1 `src/phxbringup/PhxBringup.cpp`
  unless explicitly tasked; compose v2/kernel increments in reproducible
  staging scripts.
- **Boot arguments:** `phxdebug=1` MUST remain in OpenCore `boot-args` until
  userspace `mesboot` selectors `102` and `108-112` move in-kernel. Any
  OpenCore `boot-args` change MUST stay synchronized with the sealed
  `boot_args_sha256` startup configs; otherwise startup fails closed.
- **Kernel sysctl handlers:** `SYSCTL_PROC` handlers MUST return `EBUSY` (16),
  never `EAGAIN` (35). XNU `sysctl_root()` spins forever on `EAGAIN`.
- **Live plugin replacement:** never overwrite or run `codesign` in-place on
  the live `NVMTLDriver.bundle` (causes WindowServer `SIGBUS`). Stage, sign,
  validate, atomically swap with `renamex_np(..., RENAME_SWAP)`, then
  regenerate `NMTrustList.kext` via
  `tools/security/gen-cdhash-manifest.py --emit-trust-list-kext` and rebuild
  AuxKC preserving all existing AuxKC kexts. Write `nvrm610.conf` strictly
  in-place to preserve its hardlink inode.
- **Wave32 compute interlock:** preserve the RDNA 3 interlock for MPS/NN
  workloads: `NVMTL_COMPUTE_WAVE_SIZE=32`, `RADV_PERFTEST` containing
  `cswave32`, and scoped `NVMTL_ALLOW_NN` (exact bounded process
  names only; never `1`, `all`, or `*`). Never remove it to work around a hang.
- **Hardware safety gate:** never mutate live EFI, AuxKC, NVRAM, SIP, or AMFI,
  and never reboot or dispatch live GPU workloads without explicit owner
  approval. Keep rollback scripts and backups intact. Do not auto-deploy kexts,
  alter Windows EFI, partition disks, reset NVRAM, change BIOS, or weaken OS
  security.
- **License boundaries:** keep `LICENSE`, `LICENSES/`, `THIRD_PARTY_NOTICES.md`,
  and existing license/SPDX headers intact. `src/phxaccel` and `src/nmplugin`
  are PolyForm Noncommercial 1.0.0; upstream components retain their MIT,
  GPL-2.0, and LGPL-3.0 notices. `patches/` is a historical record, not an
  apply list.

## Development, Testing & Safety Discipline

- Work offline first: run focused ASan/UBSan and Python regression tests
  (`make test` and targeted targets) before preparing any hardware candidate.
  Clearly separate CPU/dry-run validation from real GPU/VCN hardware execution;
  offline tests never authorize a hardware acceptance claim.
- Keep experiments isolated, change one variable per test, and document exact
  rollback. Do not prepare or test withdrawn build41/build42 candidates.
- Keep the repository public. Never commit credentials, serials, personal
  UUIDs, host/user paths, ROM values, raw IORegistry/ACPI/firmware dumps,
  private diagnostic logs/archives, photos, personal EFI configurations, or OS
  images. Keep raw logs and local build artifacts ignored.
- Keep docs concise and current with the live-verified baseline; remove dead
  one-off trial logs rather than accumulating references.
- Do not use Hindsight. Do not spawn subagents unless the user explicitly
  requests them.
