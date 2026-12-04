# v2 shared-surface trial package, kernel companions and recovery

This note fixes the selector-23 NVMTL/Mesa userspace pair, the matching
PhxBringup/PhxAccel kernel companions, and the only supported way to stage and
recover them. The machine-readable form is
`build/surface-pair/manifest.json`, re-read with
`python3 tools/surface_pair_package.py --verify-only`; the stage/recover tool
is `trial-stage.sh` + `trial_stage.py`, exercised by `make test-surface-pair`
(`tests/test_surface_trial_stage.py`) in isolated temporary roots.

Nothing in this pass installed, loaded, rebooted, signed a live file, wrote
EFI/AuxKC/NVRAM/sysctl, touched WindowServer or ran a GPU workload.

## Pairs

| role | commit | NVMTL bundle SHA-256 | Mesa dylib SHA-256 | Mesa inputs |
|---|---|---|---|---|
| candidate | `1d66df7` | `adea6fe9d31b1821ea063182210ec461508e3935b16254c85ee42ed60c47d2bc` | `28d588c88dbe2d4fdc4015229274340c4ebb975b104dfc3a27ea6d91634afaa1` | baseline + patches 01..19 + 0008 + 0009 + 0010 |
| rollback (this trial) | `e826c41` | `0daad8d08fc3117feafcac75e8a4aabde1e9b7f0139dc4888532f6fdcf773cf2` | `2cb548dd291cab636923a191a0fdaf0caa0fb41f3b2b9d5f91c12b42f1d06782` | baseline + 01..19 + 0008 + 0009 |
| previous offline baseline | `973673e` | `4b5370755e27932c3e52388f03caa4f6fab8dd3ad537089381f1ffca0563566e` | `9937129714db35d95d242346a525e2d6729e8e16dfbe033d7cac3204b8368067` | baseline + 01..19 + 0008 |

The earlier receipt paired e826c41's NVMTL `0daad8d0` with the 973673e Mesa
`99371297`. Corrected: `0daad8d0` belongs to e826c41 and pairs with Mesa
`2cb548dd`; `99371297` is the provider-only dylib of 973673e, whose plugin is
`4b537075`. The rollback for this trial is the complete e826c41 pair.

The Mesa baseline archive SHA-256 is
`b66b7e4b8a5a6a9049e0266209f6f719895777932f2cbcd5eeb7bcbbfd47767d`. The 19
external patches were recovered from the surviving published source archive
(`.../nullarc-radv-8ba13b55bc7b/SOURCE/patches`) after the temporary candidate
tree was removed by a host restart; the package freezes their exact hashes, so
the inputs no longer depend on that temporary tree. The three repo patches are
`0008`, `0009`, `0010`; `0010` is pinned by
`tests/test_mesa_nominate_patch.py` (SHA-256
`3027350015eaf97062afc61982036714e37d219767e8bd574fcb5279bc8ae8d3`).

## Kernel companions (pinned, built offline from this tree)

Built from kernel commit `5c19f41` with MacKernelSDK commit
`3f750085caa17ec3a7880f11c11bf4f48cd6a164`; both kexts pass
`codesign --verify --deep --strict` and are byte-identical to the existing
build36 candidate pins.

| kext | executable SHA-256 | UUID | identifier | ABI / switch |
|---|---|---|---|---|
| PhxBringup | `6fe4192311a5b58810b6449f893dde9aa3751ca8b8f3a6ea4f6e43f160b439d9` | `74942C6A-2DB9-35AD-88B1-A9D2A13D9AB1` | `org.drip.PhxBringup` | build 36 stage `V2`, ABI 1.12 (`0xC0001`), selector 23, `debug.phx_surfshare` default 0 |
| PhxAccel | `9fc92152a40c21a29ef240a4f40a260c07f01f491127d1642af647697a9d1f6d` | `8632A2AB-2500-3241-876B-F95D46515B15` | `com.luuumi.PhxAccel` | `debug.phxfb_zerocopy` default 0 (0 returns HOME and uses the CPU copy path) |

The package ships both kext bundles under `kernel/` with every file hash in the
manifest, but the userspace stage tool does **not** install them. A kernel
change goes through the EFI/AuxKC path with a full EFI backup and a reboot,
which is outside this package and this pass.

## What the live machine actually shows (read-only, 2026-12-04)

The identities recorded in `AGENTS.md` are stale for this machine. The
read-only observation in `manifest.json.live_observation` records:

- loaded `org.drip.PhxBringup` reports `phx-build = 36`, `phx-stage = "V2"`,
  `phx-startup = 1`, but its kext UUID is not the built candidate's UUID, so it
  is **not** byte-identical to the pinned PhxBringup above;
- `/Library/Extensions/PhxAccel.kext` is `c34ea49f...` / UUID `BCDEB5BD...`,
  not the pinned candidate, and it is not loaded;
- the live NVMTL executable is `1a665964...` / UUID `178F1914...` and the live
  Mesa dylib is `98271076...` / UUID `4E22A5B0...`; neither matches the
  AGENTS.md UUIDs nor any packaged pair, and the live dylib does not export the
  provider symbols, so the live path is copy-present;
- `debug.phx_surfshare`, `debug.phxfb_zerocopy` and `debug.phxfb_hwcursor` are
  unknown OIDs until the lazy sysctl table/user client and PhxAccel exist; no
  live switch value is claimed.

Consequences: the stage tool proves a live target structurally (bundle
identifier/executable/valid live signature, dylib Mach-O/install
name/signature, conf regular file, hard-link set) and freezes its actual bytes
rather than pinning a stale UUID. A kernel gate cannot be enabled from the
userspace stage alone, and the zero-copy phase additionally needs the pinned
PhxAccel loaded.

## Stage/recover safety design

`trial-stage.sh` runs `trial_stage.py`; the old in-place `cp`, `mv` of the
config, `rm -rf` bundle replacement and swallowed `codesign` errors are gone.

- **Preflight before any write.** Resolve the real bundle behind the
  `/Library/GPUBundles` symlink; dedupe aliases by real path and inode; require
  `com.nullmoth.NVMTLDriver`/`NVMTLDriver`, a Mach-O executable and a valid
  live deep signature; require a Mach-O dylib whose install name is
  `libvulkan_radeon.dylib` and whose live signature verifies; require the conf
  to be a regular file and require every hard-link name of each selected conf
  to be selected (an in-place rewrite would otherwise modify an unfrozen
  name); probe every target directory for writability and open the conf
  writable without writing; refuse if any of this cannot be shown. A partially selected binary hard-link set is refused (it would
  leave the unselected name on the old inode). The live dylib carries a hidden
  `.libvulkan_radeon.dylib.link.N` sibling from an earlier atomic install; that
  name is not a load path, so it is counted and left on its original inode, while
  any visible extra hard-link name still refuses.
- **Targets are isolated and locked.** Two distinct selected
  `NVMTLDriver.bundle` directories are separate targets with their own staged
  tree, backup names and ids (`bundle-0-*`, `bundle-1-*`); dylibs and confs get
  per-group staged paths. Aliases of the same real bundle or the same inode
  stay one target. Every target directory is `flock`ed in sorted order for the
  whole stage/recover, and the backup directory has its own exclusive lock: a
  concurrent run against another backup refuses `target-busy`, and a
  concurrent recover refuses `backup-busy`, instead of interleaving writes or
  recovery metadata.
- **Backup ownership is proven, not assumed.** The backup directory is created
  exclusively with `os.mkdir` and marked with a random token (`0700`
  directory, `0600` marker). A pre-existing directory, file or symlink target,
  a lost creation race, or any error before `mkdir` refuses `backup-exists`
  and is never read, written or removed. Only a directory this invocation
  created, with a matching inode and token, is a cleanup candidate, and only
  before the durable state records that live mutation began. Missing parent
  directories are created one level at a time and only empty ones created by
  this run are removed again.
- **Freeze before any write.** The owned private `0700` backup holds every
  target's bytes, mode, owner, flags, times and xattrs, plus the original conf
  bytes and the expected new conf bytes. The backup reads back and is verified
  before the first live write. `state.json` records the backup path, device,
  inode and token; `mutation_started` and the `written` list are fsynced
  before the first target is touched, and again before each target.
- **Sign in isolation, verify, re-hash.** Each live bundle is copied whole to
  its own staging directory, only its executable is replaced with the
  packaged candidate, and the copy is signed there
  (`codesign --force --sign - --identifier com.nullmoth.NVMTLDriver`) and
  checked with `codesign --verify --deep --strict`. The staged file set may
  differ from live only in `Contents/MacOS/NVMTLDriver` and, if it changes,
  `Contents/_CodeSignature/CodeResources` (the main executable is sealed by its
  embedded CodeDirectory, so CodeResources is usually unchanged). Info.plist
  and nested libraries must stay byte-identical. Each Mesa dylib is signed and
  verified in its own directory.
- **Atomic single-file replacement only.** Each live binary is replaced by a
  new file created in its own directory, metadata applied, fsynced, re-hashed
  and `os.replace`d over the target (the verified
  `tools/vcn_uma_power_trial.py` flow). Before each replacement the target's
  current hash must still be the frozen original (or, during rollback, the
  expected staged hash); an unexpected change refuses rather than overwriting
  it. The bundle keeps its directory, Info.plist and nested libraries. A
  grouped hard-linked dylib is installed once and the remaining names are
  hard-linked to the same new inode (temporary link + `os.replace`), so the
  group remains **one file**; install and rollback verify the shared
  `(device, inode)` rather than only equal bytes. Original binary inode
  numbers are not preserved (only the conf's is); the link relation among the
  selected names is. The conf is the one in-place write (`ftruncate` + write +
  fsync) so its inode and both hard links survive, and its inode is written
  exactly once per operation; before writing, its inode and complete link set
  must still match the frozen values, and the original bytes are restored
  through the same inode.
- **Failure is a rollback, not a half-install.** Every target is recorded
  durably before any of its paths is touched (so a two-path dylib that fails on
  the second name is still restored on both, and a crash leaves the list on
  disk), and every written target is restored in reverse order from the frozen
  backups with the original hashes verified, ending `rolled-back` or
  `rollback-incomplete` with the exact targets. `--both` has the same
  guarantee: everything is preflighted and frozen before the first location is
  touched.
- **Recovery distinguishes interruption from drift.** `recover` first proves
  the directory's marker/token and that `state.json` names this backup
  directory, takes the backup and target locks, then verifies every backup hash,
  every binary's current hash, and the conf's inode and link set, all before
  writing. An unrelated conf edit after a successful stage is a third hash with
  no matching progress record and refuses the whole recovery, leaving the edit
  and every target untouched. The only accepted third hash is the exact target
  whose durable per-target progress record (`operation`, `begin`, `before`,
  `after`) says an in-place write started and did not finish (a crash or power
  loss), **and** whose current bytes are an exact prefix -- including empty --
  of that operation's verified intended payload (`staged` bytes for install,
  the frozen `backup` bytes for restore). The record's operation and endpoint
  pair must also be the ones this target can actually pass through, and the
  install payload must still equal the knob-on transform of the verified
  original. An edit appended to a genuine fragment is not a prefix and
  refuses; it is never licensed by the record's existence alone. An unfinished
  record carried from an earlier attempt is kept as bounded history (at most
  four entries) and each entry is re-proven the same way, which admits a
  leftover earlier fragment after a crash between recording and truncating
  without adding a broad override. Recovery then restores that target's frozen
  original through its frozen inode. Once a restore is verified, its progress
  record is cleared and `state.json` is fsynced before the next target, so a
  later crash cannot leave stale permission for an already-completed write.
  `rollback` follows the same rule. A missing/corrupt backup, a replaced
  target or a foreign state refuses the whole recovery. On success it restores
  the frozen bytes/metadata, verifies every original hash, and checks the conf
  inode.

Supported replacement semantics, stated exactly: the conf is the only target
whose original inode is preserved. Every replaced binary (including each name
of a grouped hard-linked dylib) receives a new inode; grouped names are
relinked to one shared new inode rather than split into equal copies, and the
original binary inode numbers are not restored. Only one staged trial per
target set is supported at a time: the locks stop concurrent runs, but a
*sequential* second `stage` would freeze the already-staged bytes as its
"originals". Run `recover` before staging again; the first backup remains the
only source of the true live bytes until a successful recovery.

`status` is read-only and reports the candidate pins, live hashes and (outside
the offline test root) the two kernel gate values when the OIDs exist.

## Offline drills (all pass)

`tests/test_surface_trial_stage.py` runs the generated wrapper in temporary
`build/phx-surface-drill-*` roots, never a system directory:

1. stage -> recover round trip with the real candidate hashes, grouped dylib
   names staying one inode and the conf keeping its frozen inode;
2. `CodeResources` is not rewritten when signing leaves it identical;
3. a partial selection of a hard-linked dylib is refused before writing;
4. a partial selection of the in-place conf is refused even when the dylib
   names are independent, so no unfrozen hard-link name can be modified;
5. a bad staged signature refuses before any live write;
6. a corrupted backup refuses the whole recovery and leaves the staged files;
7. a failure on the second path of a two-path dylib records the target first
   and restores both names to one inode, leaving no split link state;
8. a live file changed by another process refuses recovery and is not
   overwritten;
9. a replaced conf inode refuses recovery, so the tool never writes the frozen
   bytes through a file it no longer owns;
10. a failure on the next target rolls the previous one back, conf inode intact;
11. a wrong live bundle identifier refuses;
12. an unwritable target directory refuses;
13. a hidden `.libvulkan_radeon.dylib.link.N` sibling is allowed and keeps the
    original live bytes while the load path is staged and recovered;
14. any other extra hard-link name (including an unexpected hidden one) refuses
    before writing;
15. `status` reports the manifest pins and live hashes without writing;
16. a pre-existing backup directory with a sentinel survives a `backup-exists`
    refusal byte-for-byte, including its inode and entry list;
17. a pre-existing file at the backup path survives;
18. a backup path that is a symlink to a populated directory leaves the target
    directory and sentinel untouched;
19. two concurrent stage starts with one backup produce exactly one owner and
    one refusal, and the winner's backup recovers to the originals;
20. a failure after the backup was created removes only the run's own backup
    and leaves a pre-existing parent sentinel intact;
21. `--both` on two distinct signed bundles with different resources and
    dylibs stages/recover both independently, with both signatures verified,
    distinct ids/paths, restored inodes and byte-identical originals;
22. a failure after both bundle executables were installed (the second group
    started) rolls both bundles back and verifies both signatures;
23. `--both` on symlink/hard-link aliases of one real bundle dedupes to one
    bundle, one dylib and one conf target;
24. the conf inode is written exactly once per stage and once per recover
    (write log), not once per hard-link name;
25. an abrupt crash after the first installed target leaves `status=staging`
    with a durable `written` list, and recover restores every original;
26. an abrupt crash with a partial conf write leaves a durable per-target
    progress record; recover accepts the exact prefix and restores the
    original bytes through the frozen inode;
27. an unrelated config line appended after a successful stage makes recover
    refuse (`recovery-preflight-failed`) and preserves the edit and every
    binary; removing the edit and retrying recovers;
28. a held backup lock makes recover refuse `backup-busy` without writing, and
    the retry after release succeeds;
29. a held target-directory lock makes stage refuse `target-busy` without
    creating a backup or writing a target;
30. a stale `st_dev` in the state (as after a reboot) is tolerated while the
    token and inode still identify the backup; recovery succeeds;
31. recovery metadata copied into another backup directory is refused
    (`backup-owner-mismatch`) without touching the live files;
32. an edit appended to a genuine interrupted-install fragment refuses and
    preserves the edit and the staged binaries; restoring the exact fragment
    and retrying recovers;
33. a progress record forged to the wrong operation/endpoint pair cannot
    license a prefix and refuses; restoring the genuine record recovers;
34. an interrupted restore leaves a prefix of the frozen original under the
    same inode and a `restore` progress record, and the next recover restores
    the original;
35. repeated interruption: after an install fragment, a retry records a
    restore but crashes before truncating; the carried install history proves
    the leftover fragment and the next recover succeeds;
36. after a verified restore clears its progress and `state.json` is fsynced,
    a crashed recovery plus a later operator edit cannot be accepted through
    stale permission (`recovery-preflight-failed`), with both conf links still
    one inode.

Result this pass: 36/36 PASS; `trial-stage.sh` also passes `sh -n`, and
`--verify-only` re-hashes every packaged file and all 22 patches, re-verifies
both kext signatures and re-compiles the stage program.

## Phased trial (all switches default off; none executed here)

Sysctl writes are runtime only and need separate owner authorization; a reboot
returns the source defaults (0). The stage tool never writes a sysctl.

### Phase 0 — offline (this pass)

No live change. Packages, hashes, verify-only and drills only.

### Phase 1 — shared surfaces only

1. Confirm the loaded PhxBringup is v2 build 36 with selector 23. The live
   binary is not byte-identical to the pinned candidate, so either (a) the
   owner accepts the live v2 build after a supervised read-only HELLO shows
   `debug.phx_surfshare` appears and reads 0, or (b) stage the pinned
   PhxBringup through the EFI/AuxKC path with a full EFI backup and reboot
   (separate authorization).
2. Stage userspace (root, explicit authorization):
   `sudo build/surface-pair/trial-stage.sh stage --both --backup /Users/Shared/gpu/backup/surface-pair-<stamp>`.
   The tool freezes first and writes only on a complete preflight. If the
   application is launched with `NVMTL_PHX_SURFSHARE=1` in its own environment,
   the conf line can be omitted instead; the packaged stage currently adds it.
3. Enable only the share gate: `sudo sysctl -w debug.phx_surfshare=1`;
   read back `sysctl -n debug.phx_surfshare` = 1. Keep
   `debug.phxfb_zerocopy=0`.
4. Relaunch the application. Accept only when a real GPU write on one shared
   backing is read back pixel-exact by a second process, the plugin reports the
   nominated import as wrapped, and there are no GPU/UMA faults. Record the
   evidence.

### Phase 2 — internal-display zero-copy (separate, after phase 1)

Requires the pinned PhxAccel candidate loaded. The currently installed
`c34ea49f` bundle is not that candidate and is not loaded, so this phase first
needs an authorized EFI/AuxKC stage and reboot (full EFI backup); it cannot run
from the userspace package alone.

1. Enable only the direct-scan gate: `sudo sysctl -w debug.phxfb_zerocopy=1`;
   read back = 1. Keep `debug.phx_surfshare=1`.
2. Same-load acceptance: head 0 latch counters rise, `phxfb_zc_*` counters show
   direct-scan presentation with no new faults/fallbacks, and CPU scanout copy
   count/time for the direct-scan window are zero. Confirm the HOME/internal
   panel picture is normal and pixel-correct before proceeding.

### Phase 3 — disable and restore copy-present

The order is part of the safety contract; do **not** run `recover` first.

1. **Close the direct-scan gate.** `sudo sysctl -w debug.phxfb_zerocopy=0`.
   The 0 readback proves only the flag. The handler stores 0 and calls
   `zcDisableImmediate`/`zcHome(true)` but discards its `IOReturn`
   (`(void)fb->zcDisableImmediate()` in `phxfb_zerocopy_sysctl`), so a 0
   readback is **not** proof that HOME was confirmed.
2. **Require positive HOME evidence and normal copy-present before touching
   anything else.** The counters cannot supply that proof by themselves:

   - `debug.phxfb_zc_lease_acquired` counts pins that passed the page check;
     `zcAcquireBackingLocked` releases a pin on a page mismatch *before*
     incrementing it, and `zcReleasePin` increments
     `debug.phxfb_zc_lease_released` on that successful release. A release can
     therefore exist without a matching acquire. Absolute
     `acquired == released` is unsound in both directions: page-mismatch
     releases can make a clean HOME fail the equality, and a mismatch release
     can cancel out an outstanding valid lease and make the equality pass with
     a pin still held. Do not use it as a proof.
   - `zcHomeLocked` calls `zcConfirmPresentedLocked()` on entry, so a release
     observed just after the gate closes may belong to a prior in-flight frame,
     not to the HOME transition. Define the window only after the counters have
     settled: take a snapshot, wait at least two panel refresh intervals, take
     a second snapshot, and require no new `phxfb_zc_flips` /
     `phxfb_zc_presented` between them. Only deltas inside a settled window
     mean anything.
   - A rising `debug.phxfb_zc_lease_released` (with no new flips/presented)
     proves that some pin was returned, not that the HUBP HOME address/VMID
     latch was observed. `phxfb_zc_last_status` is the last flip status, and
     `PhxDcnZeroCopyVmidsConsumed` records which VMIDs were used; neither
     reports the HOME address or VMID latch. There is no read-only positive
     HOME source in the current PhxAccel candidate.
   - `debug.phxfb_zc_present_unconfirmed` and
     `debug.phxfb_zc_scaled_release_deferred` must not rise in the settled
     window.

   For the same head-0 workload, the real copy-present counters are
   `debug.nvaccel_iop_src_surf` (frames sourced from the IOSurface; the
   zero-copy flip path increments this without a copy), `debug.nvaccel_iop_src_res`
   (frames sourced from the accelerator's own VRAM resource and CPU-copied)
   and `debug.nvaccel_iop_copy_us_sum` (cumulative microseconds in the CPU copy
   loop, one entry per copied frame). These are device-wide, not per-head;
   `debug.nvaccel_iop_ok_h0` is head 0 and `_h1`..`_h4` are the other heads.
   Keep heads 1-4 quiet (zero deltas) and require `src_surf`/`src_res` **and**
   `copy_us_sum` to rise for head 0 with no new zero-copy flips; `src_surf`
   alone includes flips and is not copy evidence.

   If positive HOME evidence is unavailable, stop here and leave both gates
   and the staged userspace in place: phase 3 stays gated. Do not run
   `recover` on a 0 readback, a stable counter, or the equality alone. The
   minimal diagnostic that would unblock it (PhxAccel only, not part of this
   round's immutable candidate) is a read-only record of the last
   `zcHomeLocked` result plus the HUBP VMID/address observed after
   `zcWaitLatched(0, fZcHomeAddr, ...)`, e.g. `debug.phxfb_zc_home_ok`,
   `debug.phxfb_zc_home_vmid`, `debug.phxfb_zc_home_addr_lo/hi` and a
   monotonic `debug.phxfb_zc_home_latched`; that is a new pinned PhxAccel
   build with its own UUID/SHA and trial plan, not this userspace package.
3. **Close/drain shared surfaces.** Quit every application that exported or
   imported a shared surface and confirm no such process remains (an active
   client is the holder; `RELEASE`/`CANCEL` stay available while the gate is
   off, so a client can always drain). Then
   `sudo sysctl -w debug.phx_surfshare=0` and read back 0.
4. **Restore user-space files.** Only now run
   `sudo build/surface-pair/trial-stage.sh recover --backup <the same backup>`.
   It proves the backup marker/token, verifies every backup and every current
   hash before writing, restores the frozen bytes/metadata (conf inode
   preserved), and removes the `NVMTL_PHX_SURFSHARE` line. If it refuses
   because of unrelated drift, do not delete the operator edit to force it;
   leave the backup in place and decide with the owner.
5. **Relaunch the application** (WindowServer separately where applicable).
   Accept when the live hashes equal the frozen originals, the conf inode is
   unchanged, the picture is normal and the CPU copy path is visible again.

Kernel staging/reboot, sysctl enablement, latch/copy-counter evidence and the
P0 drop classification are live hardware evidence. The offline package and the
drills neither produce nor claim them; they only prove the tooling and refuse
to proceed when that evidence is absent.

## Real-machine checklist (existing evidence vs pending)

1. **Two-process pixel readback.** Existing: `tools/phx_surface_xfer_probe.c`
   8/8 proves OS IOSurface authority across processes; `test_surface_binding`
   pins the CPU grant rules. Pending: a real GPU write on one shared backing
   read back pixel-exact by a second process.
2. **Same-load head 0 latch and CPU scanout copy count/time.** Existing:
   offline latch/fence and DCN handoff unit tests; counter names in
   `docs/BUILD36-DCN-ZC.md`. Pending: the hardware A/B in phase 2.
3. **P0 drop classification.** Existing: the NullMoth P0 drop rule is
   documented and unit-tested offline. Pending: no new P0 drops during the A/B
   window.
4. **Copy-present after disable.** Existing: the stage tool writes the conf
   inode once (the drills log one write per operation), keeps grouped dylib
   links one inode, and the drills prove byte-identical restoration with the
   conf inode kept; `recover` refuses unrelated drift and recovers an
   interrupted write only through its durable progress record; the kernel gates
   default 0. Pending: phase 3 on hardware, in the order above (zero-copy gate
   0, positive HOME evidence and normal copy-present, sharing applications quit
   and share gate 0, then `recover`, then relaunch).

## Rollback outside a staged trial

The stage-time backup is the recovery source for the exact live bytes; do not
substitute a packaged pair for it. If that backup is lost, the complete
e826c41 pair is the closest reproducible userspace rollback, but it is not the
live identity observed on this machine. Kernel changes are reverted only
through the EFI/AuxKC path and its full EFI backup. No EFI, AuxKC, NVRAM or
boot-set change is part of the userspace package.

## Missing offline pieces (stated, not silently skipped)

1. The live PhxBringup binary is loaded from the boot collection/EFI, which is
   not mounted; only its kextstat UUID and ioreg build/stage are observable, so
   its bytes and selector-23 ABI cannot be verified offline.
2. The installed PhxAccel is not the pinned candidate and is not loaded, so the
   zero-copy phase needs an authorized EFI/AuxKC stage and reboot before it can
   run.
3. `debug.phx_surfshare` and `debug.phxfb_zerocopy` are unreadable until the
   lazy sysctl table/client and PhxAccel exist; this pass records them as
   unknown rather than claiming a value.
4. The real-machine stage/recover, pixel readback, latch/copy-counter A/B and
   P0 classification are not run in this offline pass.
