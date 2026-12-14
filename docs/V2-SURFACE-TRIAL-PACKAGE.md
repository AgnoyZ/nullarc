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

## Current offline reseal: `build/surface-pair-fix-14ce47d` (2026-12-05)

This is the package to use for the next authorized shared-only trial. It keeps
the `bce18c1` PhxBringup bytes and the old `9fc92152` PhxAccel control, and
replaces `build/surface-pair-fix-d845ead` with the per-transport-lifetime
`0012` trace and the race-free NVMTL evidence gate. The `d845ead` package stays
frozen and verifies unchanged.

| role | commit | NVMTL SHA-256 / UUID | Mesa SHA-256 / UUID | inputs |
|---|---|---|---|---|
| candidate | `14ce47df5c2f` | `f11fad03b5ce75d05f1e9e2ef8fdea429f30f2f0850a4c568423cee56d11149d` / `E93242EF-8D05-3819-B765-6315D12FD160` | `d4362dd741709dbc82df02f5a2b4df3d103d158c50433d07e12df53c3affb64b` / `F76891B4-A15C-3C48-B13F-0DDC673477DA` | baseline + 01..19 + 0008 + 0009 + 0010 + 0011 + 0012 |
| rollback | `64d5a34e4fcd` | `d229ba6c74dc5f8f42c6db6d89707f5923df1f5108b61c48919cf4dcd0129877` / `CABDFED9-94CF-3604-8567-349F2F29322A` | `bdf08e515be98f0c29d6de6780e410ec3939cb0441ef0894fcf4fb5576dd7b51` / sealed | last sealed userspace candidate |
| previous offline | `d845ead5dc48` | `2e0aaf1de15b7a6108d95f475a05ab5a4094af6e96a71085de518eeb278fb548` / `7AA1245F-B092-359C-A184-70E622434DE1` | `319db7064016e20e27706199ffb77ca8679e7501dd113ae4fb4692568a0ee383` / `DC04B86E-C324-3201-83C3-84F0FF17F026` | baseline + 01..19 + 0008 + 0009 + 0010 + 0011 + 0012 (connection-only trace) |

`0012` in the new candidate is
`3b85c37966386210a497c9ce37d4971c5da842ff0fa1f94a619179c48d23c818`; it assigns
one registration ordinal per real `iokit_ctx` at creation and returns it with
that context's `io_connect_t`, so interleaved A/B registrations and sequential
numeric reuse are attributable. The host test drives exactly those cases through
the real `kcall` trace. The NVMTL evidence decision is now published with one
compare-exchange and read with acquire semantics, because adopt, bind and
nominate reach it under different locking; the fixture hooks exist only under
`NVMTL_SS_TEST`. Permissions, ABI and ordinary publish behavior are unchanged.

Kernel companions in the package:

| kext | built from | executable SHA-256 | UUID |
|---|---|---|---|
| PhxBringup | `bce18c1` | `b5537870ed4d0c8ba5ae4bd0900649cc4c9f2265e3e41a58de6c7c5f977fcd20` | `2428F4C0-25FA-3973-85E9-2030064D6F6D` |
| PhxAccel (unchanged control) | `5c19f41` | `9fc92152a40c21a29ef240a4f40a260c07f01f491127d1642af647697a9d1f6d` | `8632A2AB-2500-3241-876B-F95D46515B15` |

The probe bytes are reused unchanged from `d845ead` (source commit `d845ead`):
executable `1e22974564b19c35cfdcfb29c8088b44238931b0bbc748d9fd9d1142999e4b9d`, UUID
`41E6F13B-0509-398C-918C-11BC1120DD59`, self-check 48/48.

### Follow-up tool reseal: `build/surface-pair-fix-14ce47d-recover-fix`

`build/e730-followup` reseals the same `14ce47d` pair and kernel companions with
one changed file: `trial_stage.py`. It fixes recovery of a `nvrm610.conf` whose
inode survived a reboot on the same volume while the frozen `st_dev` did not
(e730 observed the device number change 16777224 -> 16777225). A changed device
is now accepted only when the inode still matches and the file is on the
CURRENT root volume; a replaced inode, split link set, changed link count, a
file on another volume, or a device change between preflight and the in-place
write still refuse. No pair, kext, probe or pin changed, and the earlier
packages stay frozen and verify unchanged.

### Follow-up pair: `build/surface-pair-fix-a6b1496` (2026-12-06)

This is the package to use for the next authorized shared-only trial. It keeps
the same kernel companions and probe and adds the provider-v3
registration/authorization split (`0013`) plus the descriptor re-check in
`trial_stage.py`. `14ce47d`, `14ce47d-recover-fix`, `d845ead`, `64d5a34`,
`4dfbbc5` and `surface-pair` stay frozen and verify unchanged.

| role | commit | NVMTL SHA-256 / UUID | Mesa SHA-256 / UUID | inputs |
|---|---|---|---|---|
| candidate | `a6b14965a808` | `5e012b4dc3255a4e5bfedc0e84d31655b38fc33384cdaa1047367abc50035919` / `C5CFD2CC-09C3-3929-BD20-B308D92B87FA` | `cc6cba9c68abfd533453e1e7033d955f85fd53cf7d08f3a9f35cc9b89e54cc5e` / `CA6BCA4B-CA86-3416-B696-9283FE158C6C` | baseline + 01..19 + 0008 + 0009 + 0010 + 0011 + 0012 + 0013 |
| rollback | `64d5a34e4fcd` | `d229ba6c74dc5f8f42c6db6d89707f5923df1f5108b61c48919cf4dcd0129877` / `CABDFED9-94CF-3604-8567-349F2F29322A` | `bdf08e515be98f0c29d6de6780e410ec3939cb0441ef0894fcf4fb5576dd7b51` / sealed | last sealed userspace candidate before 0012 |
| previous offline | `973673e` | `4b5370755e27932c3e52388f03caa4f6fab8dd3ad537089381f1ffca0563566e` | `9937129714db35d95d242346a525e2d6729e8e16dfbe033d7cac3204b8368067` | provider-only pair |

`0013` is `ad56677b3a8dbc131a6b74d34006c70bf22ba99db9220d3cfd9a17d4c9e19565`.
A gate-off HELLO is now a REGISTERED lifetime: Mesa records the exact
`(io_connect_t, per-context registration ordinal)` pair even while
`debug.phx_surfshare` withholds `SURFSHARE`, so the plugin's same-connection
renegotiation can authorize NEW surfaces after the gate opens without opening
a second connection. Authorization is re-read live at the host-import wrap
point (provider `registration_epoch`/`authorized`), while the kernel still
re-checks the gate on every selector-23 call. A superseded epoch, a closed
lifetime, an unknown/older provider ABI and a numeric `io_connect_t` reused by
a later context all keep the ordinary Host BO path; an old texture is never
rebound in place. Mesa slots, declarations, receipts and teardown are keyed by
the lifetime pair, and the plugin waits out the one in-flight same-connection
HELLO before an owner's clear returns (including a replaced lifetime's clear),
so `IOServiceClose` cannot overtake a call on a port name about to be reused.

The receipt `trial_stage.py` now also re-validates the descriptor it actually
opened (regular file, same device and inode as the run's verified pair) before
`ftruncate`, closing the `lstat`/`open` rename race that could otherwise
truncate a substitute file. The new drill
`test_conf_write_rechecks_the_opened_inode` replaces the conf between those two
lookups and asserts the substitute keeps its bytes and identity. The stage
drills now pass 38/38 against this package.

The userspace stage tool is the only installer in this package. It preflights
and writes only the NVMTL bundle, the Mesa dylib group and `nvrm610.conf`; it
never resolves or writes a kext path. `PhxAccel` is therefore not installed or
changed by a shared-only stage, and the running PhxBringup identity is accepted
as the live selector-23 provider (the package records its expected
`b5537870`/`2428F4C0` identity separately for the live HELLO). On this machine,
OpenCore loads the new PhxBringup from the internal ESP after a backup and a reboot.

### Mesa trace compile proof

`0012` is applied to the exact source tree that built the sealed Mesa candidate
(`build/surface-fix-6a0e19f3/mesa-src`, sealed `ac_darwin_kext.c`
`ed7e2925...`, `ac_darwin_iokit.c` `01a880be...`, `ac_darwin_kext.h`
`aba3945d...`). The recorded run:

```
patch -p1 --dry-run -d build/surface-fix-6a0e19f3/mesa-src \
  < mesa-patches-phoenix-work/0012-radv-darwin-gem-va-trace.patch
# then apply, rebuild the existing target, copy the dylib, reverse-apply:
build/mesa-surfshare-verify/round2/fullbuild-attempt/tools/site/bin/ninja \
  -C build/surface-fix-6a0e19f3/build-native src/amd/vulkan/libvulkan_radeon.dylib
```

The rebuild recompiled only `darwin_ac_darwin_iokit.c`,
`darwin_ac_darwin_kext.c`, `darwin_ac_darwin_drm.c` and the scanout winsys
object, and linked successfully. The source was then restored byte-for-byte
(`SOURCE_RESTORED_EXACTLY`; hashes above). A fresh link produces identical
code but the linker assigns a different `LC_UUID`, so its SHA-256 is not
reproducible byte-for-byte. The package therefore pins the sealed artifact and
the exact patch/source hashes, not a claim that every relink is bit-identical.
The current identity dylib is `d4362dd7...` / `F76891B4...`; the earlier
connection-only dylib was `319db706...`
(`build/surface-fix-415cd7/mesa-0012-build.txt`).

### NVMTL evidence and probe control

`NVMTL_PHX_SS_EVIDENCE=1` is an explicit application-environment opt-in. It
prints bounded lines at `adopt`, `export`, `nominate`, `map`, `arm`, `ready`
and `composite`, carries pid, connection and registration epoch, and performs
one read-only `READY` query between the exact ARM ACK and COMPOSITE on the same
captured client. Unset/default makes no query and changes no success, fallback,
ownership or timing. No cookie or raw pointer is printed; numeric handles are
disambiguated by pid/connection/epoch.

The probe's held-grant/no-version negative control is now a private 64x64 BGRA
surface that the consumer alone exports and never submits or arms; it must
answer `NotFound`. The main probe surface is only an observation (`NotFound`,
or `Ok` with a named version), because the production plugin may legitimately
publish that canonical backing before handoff. This removes the
non-determinism without weakening the real target checks. The default
641x361 geometry still falls back to a private image when the DRM-linear pitch
is refused; this pass does **not** claim 641x361 GPU output is fixed.

### Offline verification and runbook

From the repository root (no privileges, no live writes):

```
python3 -B tools/surface_accept_package.py --verify-only \
  --package build/surface-accept-fix-d845ead
python3 -B tools/surface_pair_package.py --verify-only \
  --package build/surface-pair-fix-a6b1496
python3 -B tools/surface_pair_package.py --verify-only \
  --package build/surface-pair-fix-14ce47d
python3 -B tools/surface_pair_package.py --verify-only \
  --package build/surface-pair-fix-14ce47d-recover-fix
python3 -B tools/surface_pair_package.py --verify-only \
  --package build/surface-pair-fix-d845ead          # previous packages stay frozen
PHX_TRIAL_PACKAGE="$PWD/build/surface-pair-fix-a6b1496" \
  python3 -B tests/test_surface_trial_stage.py
PHX_TRIAL_PACKAGE="$PWD/build/surface-pair-fix-a6b1496" \
  python3 -B build/surface-fix-415cd7/verify_stage_original.py
make test
make test-core
```

The stage/recover drills use only isolated roots (`PHX_TRIAL_ROOT` +
`PHX_TRIAL_TEST=1` + `.phx-trial-sandbox`) and pass 38/38 against this package.
`verify_stage_original.py` additionally proves that recovery restores the
backup's actual original userspace hashes and inode, not the staged candidate
pair (`build/surface-fix-415cd7/stage-actual-original.txt`).

For an authorized real shared-only trial, the sequence is:

1. Follow the [Phase 1b machine runbook](#phase-1b-machine-runbook--m2-disk0s1-opencore-one-shot-arming)
   to back up the ESP, cold-read the `bce18c1` PhxBringup, arm the next M2 boot
   and verify the new running kernel (`2428F4C0…`, build 36, stage V2, ABI 1.12).
2. After the reboot, use the **post-boot** WindowServer PID as the baseline;
   the pre-boot PID may have been terminated and recreated. Do not reuse the
   old PID as proof of continuity.
3. Stage userspace only:
   `sudo build/surface-pair-fix-a6b1496/trial-stage.sh stage --both
   --backup <private-new-backup>`. The tool freezes the actual live files
   first. It does not touch `PhxAccel` or any kext. Use this same package for
   `recover`, so recovery across a reboot accepts the conf's unchanged inode on
   the current volume.
4. Enable `debug.phx_surfshare=1` for the authorized trial. Leave direct scan
   off and record any unavailable direct-scan OIDs alongside the loaded PhxAccel
   UUID and the measured copy-present baseline. Run the sealed probe with
   `NVMTL_PHX_SURFSHARE=1 NVMTL_PHX_SS_EVIDENCE=1 RADV_DARWIN_TRACE=1`, twice
   at `--live --surface 640x360` and once at the default `--live` size of 641x361.
   Record the two-process pixel and authorization results independently of the
   production fence. For the latter, match the successful non-executable
   `GEM_VA` MAP to the exported Shared BO by PID, concrete connection, BO and
   connection lifetime. Match ARM, READY and COMPOSITE by the same connection
   and epoch, surface, plane and sequence. Require `ack == seq`, READY with
   `result=0 state=2`, and COMPOSITE with `result=0 state=3`. A probe exit of
   20 covers authorization and pixel readback.
5. Recover with `trial-stage.sh recover --backup <the same backup>` after
   quitting every sharing application and closing the gate. Recovery restores
   the actual saved originals (verified hashes and conf inode), not the staged
   `64d5a34` pair. If the kernel must be rolled back, restore the full EFI
   backup and reboot; that is a separate boot, not something the userspace
   recover or an ESP byte restore can perform on the running kernel.

## Pairs (earlier `build/surface-pair-fix-64d5a34` archive)

The sections below record the previous sealed package and remain valid for
that frozen directory; use the `a6b1496` package and runbook above for the
next trial.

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

## HOME-evidence diagnostic companion (separately pinned)

The old PhxAccel `9fc92152` candidate has no read-only proof that
`zcHomeLocked` actually observed the HUBP HOME latch, so its Phase 3 cannot be
observed. The diagnostic companion adds only that evidence and two dedicated
head-0 copy counters; it does not change scanout, latch/lease handling, the
sysctl knob ABI or any default-off path.

This revision makes the **explicit disable write** the authoritative request.
The write opens a monotonic request id before storing the gate to 0 and
performs the gate store plus the HOME attempt inside one `fZcLock` interval, so
a queued ordinary copy blocks until the request has published its own proof.
The 80-byte opaque snapshot carries the request id, gate-off generation,
state, proof source and the observation; an ordinary platform HOME from the
next copy, a sleep HOME, a fault, a refusal or an earlier presentation can
advance the diagnostic attempt counters but can never overwrite the request.
A repeated write of 0 re-reads the retained HOME address and proves that new
request from actual readback; only an explicit disable write can create that
retained address, so a sleep, fault, refusal or ordinary platform HOME cannot
donate its teardown to a later request. Re-enable, instance start/stop and
**either power transition** invalidate it: display sleep/wake and system
sleep/wake revoke the proof even while the gate is off, including a
repeated/cancelled wake, so a terminal result cannot straddle a transition
into the Phase 3 copy window.

| item | value |
|---|---|
| executable SHA-256 | `098f899ce9d000ce24ecdb8b66ac19e6ce06554b0a65e7be860ac311be5dfeaa` |
| UUID | `9E22053C-721A-314B-AC99-6D0A7EBBC404` |
| Info.plist | `CFBundleVersion` 0.3 |
| source commit | `18aa315` (request-scoped ordering, explicit-only HOME retention and power-transition revocation; the package records the full hash) |
| prior packages | `build/surface-home-evidence-2ac3b572` (`2ac3b572`/`90644331`) preserved, with `controls/PhxAccel-2ac3b572.kext`; `f7830491`/`F356E0BE` preserved at `build/surface-home-evidence-f7830491836b`; `3c6c7306`/`F0192E61` preserved at `build/surface-home-evidence-3c6c73066d76` |
| patch | `phxaccel-home-diagnostic.patch` in the package |
| import delta | only `_sysctl_handle_opaque` (exported by the live BootKernelExtensions.kc) |
| package | `build/surface-home-evidence/`, read back with `python3 -B tools/surface_home_evidence_package.py --verify-only` |
| rebuild proof | `python3 -B tools/surface_home_evidence_package.py --rebuild-check` |
| decoder | `python3 -B tools/phx_home_snapshot.py` (one `sysctl -b` read; the copy window requires exact loaded identities) |

The package keeps byte-identical copies of the old PhxAccel
`9fc92152`/`8632A2AB`, PhxBringup `6fe41923`/`74942C6A`, the candidate and
rollback NVMTL/Mesa pairs, and the prior `2ac3b572` diagnostic candidate under
`controls/`. Any other earlier diagnostic work product is preserved sealed
under `build/surface-home-evidence-<sha12>` rather than overwritten. It never
rewrites `build/surface-pair`, `build/phx30` or a preserved package.

The authoritative snapshot is `debug.phxfb_zc_home_snapshot`, one 80-byte
opaque `PhxHomeRequestSnapshot` (layout in the package README):

| field | meaning |
|---|---|
| `request` | monotonic explicit disable write id; a new write is a new request |
| `generation` | gate-off generation; changes on re-enable/reset/invalidation |
| `state` | 0 none, 1 pending, 2 complete, 3 failed, 4 unarmed |
| `source` | 0 none, 1 direct armed HOME, 2 repeated write re-verified |
| `reason` | 0 `disable` for a valid request |
| `outcome` | 1 unarmed, 2 already-home, 3 latched, 4 teardown-complete, 5 teardown-incomplete, 6 disable-complete, 7 timeout, 8 invalid |
| `vmid` | HUBP_VMID0; `0xffffffff` when the readback was invalid |
| `addr_match` | 1 = programmed HUBP address equalled the expected HOME address |
| `teardown` | bit0 contexts cleared, bit1 aperture restored |
| `observed` / `proven_latch` / `terminal` | steady HOME read back / latch proven / copy-present-safe for this request |

Only `state=complete` with `reason=disable`, `observed=1`, `proven_latch=1`,
`terminal=1`, `vmid=0`, `addr_match=1` and `teardown=3` is accepted. A bare
`unarmed` is the shared-only or reset case and is never terminal; `timeout`,
`invalid` and `teardown-incomplete` are failures. The scalar
`debug.phxfb_zc_home_*` OIDs are mirrors only: the epoch is written before the
scalar fields, so an epoch read before/after is not a coherent snapshot.

Captures (executable, no ellipses; the package README repeats them):

```
prior=$(python3 -B tools/phx_home_snapshot.py --field request)
sudo sysctl -w debug.phxfb_zerocopy=0
snap=$(sysctl -b debug.phxfb_zc_home_snapshot | xxd -p -c 1000)
python3 -B tools/phx_home_snapshot.py --payload-hex "$snap" --require-disable
req=$(python3 -B tools/phx_home_snapshot.py --payload-hex "$snap" --field request)
test "$req" -gt "$prior"
python3 -B tools/phx_home_snapshot.py --window 2.0 --expect-request "$req"
```

`--window` takes both the copy and the flip/presented baselines **after** the
terminal HOME, over the same 2.0 s quiet-head-0 window, and requires the
request/generation and kext identities to stay unchanged. These counters are
incremented only after the CPU copy loop completed a head-0 frame;
`src_surf`/`ok_h0` also count zero-copy flips and suppressed frames, and
`nvaccel_iop_flip_home` counts failed attempts, so they cannot establish
copies.

Phase gate: do not enable Phase 2 unless this diagnostic candidate is loaded
and `debug.phxfb_zc_home_snapshot` exists. With only `9fc92152`, a
shared-surface trial is allowed but direct scan must stay off.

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
4. Run the bounded acceptance workload against the live selector-23 slice and
   record its output:

   ```
   make build/phx_surface_accept
   ./build/phx_surface_accept --live              # --surface WxH optional (default 641x361)
   ./build/phx_surface_accept --self-check        # non-GPU; safe on any host
   ```

   The workload (source `tools/phx_surface_accept.mm`, frozen with its sources
   in `build/surface-accept/`; `python3 -B tools/surface_accept_package.py
   --verify-only|--rebuild-check`) uses two independent PIDs. The producer
   creates a real IOSurface and Metal renders/clears two distinguishable
   generations over a CPU sentinel; completion is polled against a bounded
   timeout rather than an unbounded `waitUntilCompleted`. A second exec'd
   process receives only a Mach port right, names the same object through
   `IOSurfaceLookupFromMachPort`, and reads both generations back pixel-exact
   with pitch/bounds-aware checks. Two no-right processes prove authorization:
   one has neither port nor id, and one knows the **real** target surface id,
   carries the **real valid export cookie** and opens the real selector-23
   client, but never received the surface object — so only the IOSurface right
   is missing and the kernel must refuse IMPORT as `phx::Status::NotFound` (4),
   not `Unsupported` (7, gate off) and not an I/O error. The separate
   held-object/bad-cookie control stays in the consumer (`StaleHandle` 5). The
   production client (`src/uapi/phx_surf_share_c.cpp` over
   `phx::share::Client`) performs a geometry-negative EXPORT (`BadArgument` 3),
   the real EXPORT, that bad-cookie IMPORT, the real IMPORT in the consumer
   (held valid through the final readback) and READY (`NotFound` 4, proving the
   grant was held). Consumer-side failures propagate through its exit code.

   Exit 0 means the selector-23 fence (ARM/READY/COMPOSITE) was established.
   Exit 20 means **both ends' authorization and the pixel phases are proven**
   and the only missing observation is the same-connection real RADV/N48N submit
   ticket: ARM needs a sequence that connection actually submitted, a Metal
   completion is not an N48N submit, and this standalone process performs no
   RADV submit — record that explicitly, never as a pass. Exit 1 is a failure,
   including: SURFSHARE withheld, any positive EXPORT/IMPORT not Ok, a negative
   control refused for the wrong reason (I/O, gate-off or unexpected Ok), a
   Metal/Mach/pipe/child timeout, any consumer check failure, or an ARM accepted
   without a submit. Exit 3 is the 180 s process-wide deadline expiring in a
   synchronous Metal/IOKit call; its handler writes nothing, so a full stderr
   pipe cannot defeat the deadline. A missing gate or a timeout can never yield
   20. CPU or Metal bytes alone can never turn the fence leg green.

   Refusal codes are exact. `PhxSurfaceShare.cpp` writes the raw `phx::Status`
   into the selector-23 struct, so the IOReturn-style "StaleHandle maps to
   NotFound" alias does not apply: a bad-cookie IMPORT and a no-ticket ARM must
   both answer `StaleHandle` (5), while `NotFound` (4) is accepted only for the
   no-right IMPORT and the no-version READY. A wire `NotFound` where
   `StaleHandle` is required is a failed check and cannot produce exit 20.

   Cleanup and bounds: only a positive pid this process itself forked is waited
   on or signalled, so a failed fork (`pid < 0`) never reaches `waitpid(-1)`
   (whose `ECHILD == -1` could look like the pid and a false success) or
   `kill(-1, SIGKILL)`; a timed-out child is killed and reaped by its exact pid.
   The consumer's Mach-name handshake read is bounded (10 s), SIGPIPE is
   ignored so a closed pipe (EPIPE) still reaps the child, and if the first GPU
   generation does not complete within its 10 s bound the surface is withheld
   (no port is sent). Inner waits are 10 s; a synchronous call that never
   returns is caught by the 180 s outer deadline.

5. Relaunch the application. Accept only when a real GPU write on one shared
   backing is read back pixel-exact by a second process, the plugin reports the
   nominated import as wrapped, and there are no GPU/UMA faults. Record the
   evidence.

### Phase 1b — generation-0 ARM fix (offline candidate; live run not executed here)

The live Phase 1 run under `64d5a34` proved the probe's authorization and pixel legs at 640x360 (exit 20)
but the production ARM returned `BadArgument` (-2/3) for every real ticket. Source root cause:
`Scheduler::init` starts at generation 0, `submit()` puts that 0 into the real `Ticket`, and
`SurfaceReady::arm` rejected `ticketGeneration == 0` before asking the scheduler about the exact ticket.
`bce18c1` removes only that special case; the generation equality, exact-ticket result, producer,
backing and threshold checks are unchanged. A regression now drives the REAL `Scheduler` over the fake
GPU (generation-0 ticket: Producing -> Ready -> Composited; wrong generation/backing/producer and a
pre-reset ticket after `softReset` still refused).

Sealed kernel candidate (offline only):

- Package `build/surface-bringup-fix-bce18c1`, commit `bce18c1` (baseline `a65505c`).
- `PhxBringup` SHA-256 `b5537870ed4d0c8ba5ae4bd0900649cc4c9f2265e3e41a58de6c7c5f977fcd20`,
  UUID `2428F4C0-25FA-3973-85E9-2030064D6F6D`, `codesign --verify --deep --strict` OK.
- Rollback pair: `6fe4192311a5b58810b6449f893dde9aa3751ca8b8f3a6ea4f6e43f160b439d9` /
  `74942C6A-2DB9-35AD-88B1-A9D2A13D9AB1`, as sealed in `build/surface-pair-fix-64d5a34/kernel/`.
- `PhxAccel` unchanged: `9fc92152…` / `8632A2AB-…`.
- Verify: `python3 -B tools/surface_bringup_package.py --verify-only --package build/surface-bringup-fix-bce18c1`.
  Rebuild: add `--rebuild-check --sdk-repo <MacKernelSDK>`; it reproduces the same SHA-256 and UUID.

Sealed acceptance probe:

- Package `build/surface-accept-fix-bce18c1`, SHA-256
  `290fdbbbfc3c2c1e07c48e07a7b48de5465048768fd6d54d2bc4e690af0ced26`,
  UUID `B64ECC4B-1309-37C0-B6EB-1DEABF982906`, ad-hoc signed; `--self-check` 48 passed / 0 failed;
  `--verify-only` and `--rebuild-check` read back.
- The BGRA IOSurface now declares `kIOSurfaceBytesPerElement=4`; the Metal texture check no longer claims
  zero-copy (a private-image fallback is a copy), and the default 641x361 real row padding plus the
  visible-length/page-span checks are unchanged.

For the next live run, use the `a6b1496` userspace and its embedded `d845ead`
probe from the current reseal above. The probe's production Metal path loads
NVMTL/RADV and can emit the fence evidence while the standalone selector-23
client checks authority and pixels. ARM verifies the exact ticket against the
connection's writable grant, VMID and backing. Inspect the separate `GEM_VA`
record to attribute the mapped BO and permissions. At 641x361, a 2624-byte
row can still select a copied private image; record the actual GPU clear and
pixel readback outcome. Restore the saved userspace backup after the trial.

#### Phase 1b machine runbook — M2, `disk0s1` OpenCore, one-shot arming

Scope is the shared-surface trial only: `debug.phx_surfshare=1`,
internal copy-present and the existing PhxAccel. This
adds the machine-specific boot steps to the Phase 1b acceptance above; the root
cause, hashes and rollback bytes above are unchanged.

**What the current boot already used.** This M2 boot consumed its `phxfb-boot`
one-shot. `PhxAccel::takeBootArming` refuses the panel on the next boot when the
variable is absent, so the next boot must be armed again before rebooting; use
the same persistence path as `tools/build34_startup_host.py prepare_restart`
(nothing new). The startup job `local.phxv2startup.plist`
(`RunAtLoad`/`LaunchOnlyOnce`/root, `--config startup-config.m2.json`),
`startup-config.m2.json` (`desktop=m2`, `claim=true`, `expect_build=36`,
`hidpi=explicit`, sealed boot-args contract) and auto-login
(`/etc/kcpassword`, owner account) stay byte-for-byte unchanged. Back up the
config directory and the startup plists before arming; rewrite neither.

**Arm once, after the ESP passes cold readback and before the supervised reboot.**

```sh
sudo nvram phxfb-boot=1
sudo nvram IONVRAM-FORCESYNCNOW-PROPERTY=phxfb
sudo nvram -x phxfb-boot                       # data MQ== (1)
ioreg -p IODeviceTree -n options -r -d 1 -a    # phxfb-boot length 1, 0x31
sync
```

Read back `nvram phxfb-boot` = 1, the IORegistry options blob above = 1, and the
raw `boot-args` digest unchanged from the sealed contract. Record the readback
in the trial directory. If any disagree, cancel the one-shot, restore the ESP
files from the verified backup and stop before rebooting.

**Cancel before the reboot.** If the boot is cancelled for any reason:

```sh
sudo nvram -d phxfb-boot
sudo nvram IONVRAM-FORCESYNCNOW-PROPERTY=phxfb
sync
nvram phxfb-boot                               # must print "not found"
```

If a boot does not consume the reservation (AuxKC failure, panic, power loss),
clear it from Recovery with `nvram -d phxfb-boot`, or boot once with
`-phxfboff`, and verify it is absent before the next attempt. The startup
journal is `/var/db/phx-v2-startup/state.json` and
`/var/log/phxv2startup.log`.

**Kernel delivery: `disk0s1` OpenCore, not AuxKC.** The established path is the
OpenCore ESP on `disk0s1` (`EFI/OC/Kexts/PhxBringup.kext`). Mount it only for
the supervised stage, take a full EFI backup first (entire `EFI/` tree, then
verify the backup by cold readback), and record the ESP partition identity from
the precheck. Replace only `PhxBringup.kext`; do not repartition, do not touch
the Windows EFI, NVRAM boot order or security settings. A verified
OpenCore-injected PhxBringup needs **no** AuxKC replacement: OpenCore injects
the kext into the boot kernel collection, so `/Library/Extensions` and the AuxKC
are left alone.

After writing the candidate kext, read the **ESP file** back cold (not the
running kext) and require the `bce18c1` values from the table above: executable
SHA-256 `b5537870…`, Info.plist
`ed2932efc0bec7ed2cf3610802d549a8e7bc8eccc576d23d3b949a83e8f26070`, Mach-O UUID
`2428F4C0-25FA-3973-85E9-2030064D6F6D`, and `codesign --verify --deep --strict`
OK on the bundle. A mismatch means restore the full EFI backup and do not boot
the candidate. The generic procedure and failure criteria are in
`docs/V2-STARTUP.md` §"Live cold-boot acceptance", steps 1 and 4.

**Retain the installed PhxAccel.** Phase 1b does not install the packaged
`9fc92152…`/`8632A2AB…` control. The live `/Library/Extensions/PhxAccel.kext`
(`c34ea49f…` / UUID `BCDEB5BD…`, ad-hoc, KextPolicy allowed) stays as is; a
verified OpenCore-injected PhxBringup is the only new kernel byte. Leave
`/Library/Extensions`, the AuxKC, `local.phxv2startup` and auto-login unchanged.

**Confirm the boot before staging userspace.** After the supervised reboot, with
the desktop up, require all of these read-only checks before running
`trial-stage.sh stage`:

- loaded `org.drip.PhxBringup` is `2428F4C0-25FA-3973-85E9-2030064D6F6D`
  (`kmutil showloaded -b org.drip.PhxBringup`), `phx-build = 36`,
  `phx-stage = V2`, and `phxctl hello` reports `hello_abi = 0xC0001` (ABI 1.12,
  selector 23 present);
- the one-shot was consumed (`nvram phxfb-boot` not found), `PhxAMDFB` is
  present with head 0;
- startup reached the M2 claim path: `phx-startup` bit 4 set (value ≥ 17),
  `nmxgpu-claimed` true, exactly one `NMXAccel`, and `PhxAccel` +
  `IOAcceleratorFamily2` loaded (`kextstat`);
- Metal sees exactly one device for the 780M. With the retained `BCDEB5BD…`
  PhxAccel, record `debug.nvaccel_iop_ok_h0`, `debug.nvaccel_iop_src_surf`,
  `debug.nvaccel_iop_copy_us_sum`, and `debug.phxfb_vbl_n` before and after
  a quiet head-0 window. The first three should advance with the panel active.
  The retained build can lack `debug.phxfb_zerocopy` and the dedicated
  `debug.nvaccel_iop_copy_h0*` counters; record them as unavailable if absent.
  If the direct-scan switch is present, confirm it reads 0 before proceeding.
- no new wait timeout, hang, soft reset, or UMA fault.

If any check fails, stop; do not stage userspace and do not retry the claim in
the same boot (the kernel claim is once per boot).

**Rollback, two layers.** Userspace rollback is `trial-stage.sh recover --backup
<the stage backup>` after quitting the sharing applications and setting
`debug.phx_surfshare=0`; it restores the frozen NVMTL/Mesa bytes and the conf
inode. Verify signatures, saved hashes, the post-boot WindowServer PID, one
Metal device and moving copy-present counters. EFI rollback is separate:
restore the changed files in `EFI/OC/Kexts/PhxBringup.kext` from the full ESP
backup and cold-read the restored file back to `6fe41923…` / `74942C6A…`.
The original kernel loads on the next boot. Any immediate rollback reboot is
a separate action from restoring the ESP bytes.

### Phase 2 — internal-display zero-copy (separate, after phase 1)

Requires the **HOME-evidence diagnostic** PhxAccel candidate
(`098f899c...`/`9E22053C...`) loaded and `debug.phxfb_zc_home_snapshot`
present. The currently installed `c34ea49f` bundle is neither, so this phase
first needs an authorized EFI/AuxKC stage and reboot (full EFI backup); it
cannot run from the userspace package alone. Do not enable this phase with the
old `9fc92152` candidate: its HOME transition cannot be observed, so Phase 3
would have to fall back to the unsound counter heuristics.

1. Enable only the direct-scan gate: `sudo sysctl -w debug.phxfb_zerocopy=1`;
   read back = 1. Keep `debug.phx_surfshare=1`.
2. Same-load acceptance: head 0 latch counters rise, `phxfb_zc_*` counters show
   direct-scan presentation with no new faults/fallbacks, and
   `debug.nvaccel_iop_copy_h0` / `_copy_h0_us_sum` deltas are zero for the
   direct-scan window (the older `src_surf`/`ok_h0` counters also count flips
   and cannot prove zero copies). Confirm the HOME/internal panel picture is
   normal and pixel-correct before proceeding.

### Phase 3 — disable and restore copy-present

The order is part of the safety contract; do **not** run `recover` first.
Run it only after the display and system power have settled awake: any sleep,
wake, system sleep/wake or repeated/cancelled wake revokes the proof even with
the gate off, and the window will reject the stale result.

**If freshness is lost to a power transition, re-closing does not restore it.**
The transition clears `fZcRetainedHomeAddr`/`fZcRetainedHomeFmt` and leaves
`fZcArmed` false after the earlier successful teardown. A subsequent
`sudo sysctl -w debug.phxfb_zerocopy=0` (the gate is already 0) opens a new
request id but has no armed pipe and no retained HOME to re-read, so it
publishes `state=unarmed` (4), `outcome=unarmed` (1), `terminal=0`,
`source=none`; `--require-disable` and `--window` refuse it. That unarmed
result is **not** a verified HOME proof: do not run `recover` or close the
share gate on it, do not loop the disable write, and do not re-enable or
overwrite files to force a pass. The established paths are: (a) an explicitly
authorized fresh direct-scan period — enable `debug.phxfb_zerocopy=1`, let the
display actually arm and present a direct-scan frame (the Phase 2 acceptance
for that new period), then write `0`; this produces a new request/generation
with its own direct HOME proof and same-request window; or (b) if a fresh
direct-scan period is not acceptable, reboot (the sysctls are runtime-only, so
both gates return to their 0 defaults and the display is back on the copy
path), then run the shared-surface recovery: quit the sharing clients,
`debug.phx_surfshare=0`, `trial-stage.sh recover`, relaunch. Until one of
those is done, stop Phase 3 in place with both gates and the staged userspace
unchanged and escalate to the owner.

1. **Close the direct-scan gate.** `sudo sysctl -w debug.phxfb_zerocopy=0`.
   The diagnostic write opens a monotonic request id before storing 0, and
   performs the gate store plus the HOME attempt under the same `fZcLock`, so
   a queued ordinary copy cannot return HOME first and leave this write
   looking unarmed. The 0 readback alone is still only the flag; require the
   request's own proof from one opaque read:

   ```
   prior=$(python3 -B tools/phx_home_snapshot.py --field request)
   sudo sysctl -w debug.phxfb_zerocopy=0
   snap=$(sysctl -b debug.phxfb_zc_home_snapshot | xxd -p -c 1000)
   python3 -B tools/phx_home_snapshot.py --payload-hex "$snap" --require-disable
   req=$(python3 -B tools/phx_home_snapshot.py --payload-hex "$snap" --field request)
   test "$req" -gt "$prior"
   ```

   Require `state=complete`, `reason=disable`, `outcome=6` (or `2` for a
   repeated write that re-verified the retained HOME), `observed=1`,
   `proven_latch=1`, `terminal=1`, `vmid=0`, `addr_match=1`, `teardown=3` and
   `gate_off=1`, with `request` greater than the prior one. A prior
   presentation, sleep HOME or ordinary copy-path platform HOME cannot satisfy
   this request; `teardown-incomplete` (5) proves the latch but not
   copy-present safety; `timeout`/`invalid` are failures; `unarmed` (4) is the
   shared-only or reset case and is never terminal. Decode one opaque read;
   the scalar mirrors are not a substitute because the epoch is written before
   the fields.
2. **Require the same-request copy-present window before touching anything
   else.** Run:

   ```
   python3 -B tools/phx_home_snapshot.py --window 2.0 \
       --expect-request "$req" \
       --expect-manifest build/surface-home-evidence/manifest.json
   ```

   The window refuses to run without exact loaded identities: both
   `com.luuumi.PhxAccel` (this candidate's UUID) and `org.drip.PhxBringup`
   (the packaged `6fe41923`/`74942C6A` control) must appear exactly once in a
   successful `kextstat -l` listing with those UUIDs. An empty, partial,
   duplicate or failed listing is a failure, never a stable identity. If this
   trial deliberately uses a different compatible live PhxBringup, pass
   `--expect-accel-uuid` and `--expect-bringup-uuid` with the exact loaded
   UUIDs only after verifying that build supports selector 23/ABI and the HOME
   snapshot; never reuse a control UUID for a different loaded bundle. The
   window also requires `debug.phxfb_zerocopy=0` at both boundaries, then
   takes both the head-0 copy and the `phxfb_zc_flips`/`presented` baselines
   **after** that terminal HOME, over the same 2.0 s quiet-head-0 window. It
   reads the end snapshot after the final counter and identity read, so an
   invalidation during those reads fails it instead of accepting the stale
   start request. It requires `nvaccel_iop_copy_h0` and `_copy_h0_us_sum`
   deltas > 0, zero new `phxfb_zc_flips`/`phxfb_zc_presented`,
   `nvaccel_iop_ok_h1`..`_h4` quiet, and unchanged request/generation and
   kext identities. If the snapshot is absent (the old candidate), not this
   request, or any required value is missing, stop here: phase 3 stays gated
   and both gates and the staged userspace stay in place. Do not run `recover`
   on the old `acquired == released` equality; a page-mismatch release is
   counted without an acquire, so that equality can fail on a clean HOME or
   pass with an outstanding lease.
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
   pins the CPU grant rules; `tools/phx_surface_accept.mm` (frozen in
   `build/surface-accept/`, `make test-surface-accept`) adds the full workload
   and its non-GPU self-check, and its `--live` mode performs the real GPU
   writes and the cross-process pixel-exact reads. Pending: run `--live` on
   hardware. The workload's selector-23 ARM/READY/COMPOSITE leg stays SKIP
   standalone (no N48N submit ticket); the RADV winsys submitter must record
   that submit, so the fence is a missing observation, not a pass.
2. **Same-load head 0 latch and CPU scanout copy count/time.** Existing:
   offline latch/fence and DCN handoff unit tests, `test_phx_dcn_home`
   (unarmed/retained/timeout/success/repeat/invalidate/ordinary-copy/racing/
   epoch plus the head-0 copy branch), `tools/phx_home_snapshot.py`, and the
   diagnostic candidate's `phxfb_zc_home_*` request snapshot and
   `nvaccel_iop_copy_h0*` counters. Pending: the hardware A/B in phase 2 and
   the phase 3 windows.
3. **P0 drop classification.** Existing: the NullMoth P0 drop rule is
   documented and unit-tested offline. Pending: no new P0 drops during the A/B
   window.
4. **Copy-present after disable.** Existing: the stage tool writes the conf
   inode once (the drills log one write per operation), keeps grouped dylib
   links one inode, and the drills prove byte-identical restoration with the
   conf inode kept; `recover` refuses unrelated drift and recovers an
   interrupted write only through its durable progress record; the kernel gates
   default 0. The diagnostic candidate supplies the request-scoped HOME
   proof and the dedicated head-0 copy counters. Pending: phase 3 on
   hardware, in the order above (zero-copy gate 0, state=complete + reason=
   disable + terminal + same-request copy delta, sharing applications quit and
   share gate 0, then `recover`, then relaunch).

## Rollback outside a staged trial

The stage-time backup is the recovery source for the exact live bytes; do not
substitute a packaged pair for it. If that backup is lost, the complete
e826c41 pair is the closest reproducible userspace rollback, but it is not the
live identity observed on this machine. Kernel changes are reverted only
through the EFI/AuxKC path and its full EFI backup. No EFI, AuxKC, NVRAM or
boot-set change is part of the userspace package.

## Rollback: shared-surface only vs after a direct-scan trial

These are different states and must not be described by the same evidence:

- **Shared-surface rollback (direct scan never started).** The direct-scan gate
  `debug.phxfb_zerocopy` stayed 0 for the whole trial; `debug.phx_surfshare`
  was 1 to run the shared path and is closed during recovery. The snapshot is
  `state=none` (0) or `unarmed` (4) and never `complete`; do not run
  `--require-disable` or `--window`. There is no HOME transition to prove and
  no direct-scan teardown to claim. Quit the sharing clients, set
  `debug.phx_surfshare=0`, run the surface-pair recover, relaunch. Restore the
  old PhxAccel control only if the diagnostic kext was installed; the
  shared-only trial did not depend on its HOME evidence.
- **Rollback after a direct-scan trial.** Require one opaque snapshot with
  `state=complete`, `reason=disable`, `outcome=6`/`2`, `observed=1`,
  `proven_latch=1`, `terminal=1`, `vmid=0`, `addr_match=1`, `teardown=3`, the
  current request id and the same-request 2.0 s head-0 copy window, in the
  Phase 3 order. Only then quit the sharing clients, set
  `debug.phx_surfshare=0`, run the surface-pair recover, relaunch, and restore
  the old PhxAccel `9fc92152`/`8632A2AB` (or the live B20053A6) from the
  diagnostic package's `controls/`. PhxBringup `6fe41923`/`74942C6A`, the
  NVMTL/Mesa candidate/rollback pairs and the preserved `2ac3b572` diagnostic
  are separate controls and stay unchanged.
- `teardown-incomplete` (5) proves the latch but not copy-present safety;
  do not treat it as either rollback state, and do not run `recover` on it.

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
