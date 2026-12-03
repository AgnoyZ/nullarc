# Surface-share provider: source boundary, candidate ABI, and evidence

## What was checked (offline, this tree only)

- `git grep` over this tree and every branch in `refs/heads/`:
  - `phx_ss_adopt_process_client` and `phx_ss_note_submit` had **no producer**
    outside their own definition and tests. The Metal plugin
    (`src/nmplugin/nvmtl_surf_share.c`) borrows via `phx_ss_process_client()`
    and uses `phx_ss_last_submit()`, but nothing called the registration or
    recorded a real submit through the C ABI.
  - No `phx_ss_*`/surfshare hook exists in `mesa-patches-build34/` or
    `mesa-patches-phoenix/`. The RADV/NVMTL doc claim that selector 23 was
    "wired into the RADV Darwin winsys" described the offline adapter
    `src/winsys/radv_r3n_winsys.cpp`, which is compiled only into host tests.
- Real production RADV/dylib boundary:
  - Base Mesa `f5cb8ee032adabef599ae892ec4e42d796b84da9` +
    Cobalt64 `reference/Cobalt64/mesa-patches/0001..0009` +
    `mesa-patches-phoenix/0001..0007` (see that README). No complete Mesa
    checkout exists on this machine, so no dylib could be rebuilt or executed.
  - The submitter connection is opened by `acd_kext_open_iokit()` in
    `src/amd/common/darwin/ac_darwin_iokit.c` (phoenix patches 0003 and 0005,
    the latter opening through `NMXAccel` type `N48N` when sandboxed). The
    kernel records every successful submit on that `io_connect_t`
    (`IOAccelPhxNativeClient::noteTicket`, `recentTicket` in
    `src/phxbringup/v2/PhxNativeClient.cpp`). A different `IOServiceOpen` can
    pass Hello/SURFSHARE but its ARM is always refused: it never saw the ticket.

## Candidate ABI added in this tree (composable with a Mesa patch)

Exported by the rebuilt `src/nmplugin/NVMTLDriver.new` bundle (verified with
`nm -gU`):

- `phx_ss_client *phx_ss_adopt_n48n_connection(uint64_t connection, int *capableOut)`
  — wrap the RADV winsys's **already-open** `io_connect_t` as the one
  process-global connection; no second `IOServiceOpen`, borrowed transport
  never `IOServiceClose`s the caller's connection.
- `void phx_ss_note_submit_for_surface(uint64_t seq, uint32_t surfaceID, uint32_t plane, uint32_t generation)`
  and `uint64_t phx_ss_last_submit_for_surface(uint32_t surfaceID, uint32_t plane, uint32_t *generationOut)`
  — per-surface/plane ticket ring so a frame for one backing is never fenced
  with another surface's newest ticket.
- `phx_ss_process_client()` now returns one C handle over the single C++
  `phx::share::processClient()` registry (the C shim no longer keeps an
  isolated `gProcessClient` with its own `Client`).
- `nvmtl_surf_share_publish()` refuses an empty or mismatched ARM ACK instead
  of `acked ? acked : seq`; only the exact kernel-ACKed ticket is COMPOSITEd.

Version boundary: this is a **userspace producer-side ABI** in the NVMTLDriver
bundle. It needs a matching Mesa phoenix patch (not present here) that, after
`acd_kext_open_iokit()` succeeds, calls
`phx_ss_adopt_n48n_connection((uint64_t)conn, &capable)`, and after each
successful `ACD_SEL_SUBMIT` calls
`phx_ss_note_submit_for_surface(seq, surfaceID, plane, generation)`, clearing
the registration before closing the connection. Without that patch the path
fails open to the old one. No kernel/kext ABI or build41/build42 is involved.

## Reproducible offline checks (this commit)

- `make test` — full suite, including `test_surf_share_publish` (ACK mismatch,
  per-surface interleaved tickets, single process-global including a C++
  winsys-owned client borrowed through C) and `test_nvmtl_publish` (the real
  plugin publish path: no cross-surface ticket, exact ACK, mismatch refused).
- `build/phx_surface_xfer_probe` — 8 passed, 0 failed: real Mac two-process
  IOSurface authority over a Mach port (exec + bootstrap because fork breaks
  IOSurface/Mach state on macOS). This is **not** a capability/selector-23 or
  GPU test: with the gate off both live legs are SKIP.
- `src/nmplugin/build.sh` rebuilt NVMTLDriver.new; `nm -gU` shows all new
  `phx_ss_*` symbols. No install, load, plugin replacement, EFI/AuxKC/NVRAM,
  WindowServer, NVMTL runtime or reboot was touched.
- `tools/build36_surface_package.py --verify-only` OK; kext identities
  unchanged by this userspace-only change.

Still missing (hardware): a Mesa phoenix patch adopting the connection, a live
PhxBringup with `debug.phx_surfshare=1`, RADV submit → ARM/COMPOSITE on the
same connection, DCN latch/HOME and bit-exact scanout. No such claim is made.
