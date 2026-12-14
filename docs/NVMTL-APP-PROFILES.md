# NVMTL per-application compile and runtime profiles

Status: compile profiles are implemented on the baseline stack; per-process
runtime sync options are Item #68 Stage 1 (offline-validated; no hardware run,
no live A/B benchmark yet).

## What the audit found

- **App identity.** The plugin already decides per-process behaviour from
  `getprogname()`: the allow-list, the WindowServer exclusions, the
  Chrome-family ANGLE default and the `NVMTL_NVENCVT` process list. No bundle
  identifier or code-signing identity is consulted anywhere, so a profile is
  matched on the executable name and nothing else.
- **Configuration path.** `/Library/GPUBundles/nvmtl/nvrm610.conf` already lets
  an operator set `NVMTL_*`/`NVK_*`/`NVRM_*` switches, globally and only when
  the environment has not already set them. Profiles follow the same
  precedence rule.
- **Compile-affecting switches.** Of the large set of `NVMTL_*` switches,
  exactly one changes the text or SPIR-V this driver generates:
  `NVMTL_NO_AIR_UNROLL`. It decides whether the AIR reader runs the
  loop-unroll pipeline and it marks the translator cache tag (`-u2`). Every
  other switch audited changes runtime or pipeline state, and Mesa keys that
  state itself. Only `unroll` is therefore a compile option; adding another
  requires the same evidence.
- **Runtime sync switches.** `NVMTL_SURFACE_COMMIT_WAIT`,
  `NVMTL_SCHEDULE_AFTER_SURFACE_WRITES`, and `NVMTL_WS_WAIT_INTERNAL` change
  ordering and CPU/GPU overlap but never generated shader code. They are
  exposed as per-process runtime options that do not affect any cache key.
- **Cache keys.** AIR text, SPIR-V, function-constant, linked, variant and
  reflection entries are keyed on content and the translator build. None of
  them had a notion of a per-app configuration, so two profiles assigning
  different compile options in one login session could collide if the option
  were ever added without a key change. The metallib index and library-key
  memo are derived from the library bytes/path and do not compile, so they are
  deliberately not profile-scoped.

## File format

`/Library/GPUBundles/nvmtl/app-profiles.conf` (override with
`NVMTL_APP_PROFILES=<path>`):

```
# comment
profile <name> [unroll=0|1]
               [surface_commit_wait=0|1|inherit]
               [schedule_after_surface_writes=0|1|inherit]
               [ws_wait_internal=0|1|inherit]
               [surface_commit_wait_ms=1..2000|inherit]...
app <executable-or-*> <profile-name>
deny <executable-or-*>
```

- Rules are tried in file order and the first match wins, exactly like the
  allow-list, so put specific apps before a `*` line.
- The executable is the `getprogname()` value (a base name, not a path); `*`
  matches any process.
- `deny` selects the default profile for that process.
- A malformed file (unknown directive, unknown option, missing profile name,
  over-long directive) is refused as a whole and logged; the process then uses
  the default profile. A typo never silently changes one app's compilation.
- The system file must be root-owned and not group/world writable. An
  explicitly named `NVMTL_APP_PROFILES` file may be owned by the invoking user
  or root, but nobody else may write it.

Precedence:

- **Compile option `unroll` (unchanged):** an explicit environment variable,
  or a switch already set by `nvrm610.conf`, wins; a profile only fills a
  switch that is still unset, and the cache tag reflects the effective option.
- **Runtime sync options:** a tristate value in the matched profile overrides
  the global `nvrm610.conf`/environment default for that process in both
  directions (`0` disables even if global is `1`; `1` enables even if global
  is `0`). `inherit` (`-1`, or omitting the option) keeps today's exact
  `NVMTL_*` environment behavior. When `app-profiles.conf` is absent, has no
  matching rule, or the option is `inherit`, behavior is byte-for-byte the
  same as before.
- `surface_commit_wait` still excludes `WindowServer` unconditionally and
  still honours the `NVMTL_NO_SURFACE_COMMIT_WAIT` kill switch; a profile
  cannot re-enable either. `surface_commit_wait_ms` is clamped to 1..2000;
  an explicit profile value wins over a valid `NVMTL_SURFACE_COMMIT_WAIT_MS`,
  otherwise the existing env value/default 250 ms applies.
- `ws_wait_internal` only has effect in `WindowServer`; it is ignored in
  ordinary apps by the existing `ws` guard.

All runtime resolution happens once per process through the existing
`dispatch_once` profile cache; there is no per-command-buffer file read or
string parse on the command-buffer hot path. Changing a profile requires
restarting the affected process, just like changing `nvrm610.conf`.

## Cache separation and invalidation

A matched profile adds one component to each shader cache name:

```
<sha>.<stage>.<xlateTag>.<profile>.c3.spv     SPIR-V family
<airsha>.<u0|u2>.<contract>.<profile>.cll     AIR text
```

`<profile>` is `p1-<16 hex of SHA-256(schema|name|unroll=...)>`. The profile
name and every compile-affecting option are in that digest, so:

- two profiles that compile differently never share an entry;
- changing a profile's options makes its old entries unreachable;
- bumping `NVMTL_APP_PROFILE_SCHEMA` makes every older profile entry
  unreachable, and the SPIR-V stale sweep drops names whose profile component
  is not from the current schema.

The sweep keeps other current-schema profiles: another app running now may own
them, and deleting them would only make it recompile.

The default profile's tag is the empty string, so an unprofiled process
produces exactly the Item #32 file names and record format. The Mesa disk cache
namespace gains the profile component only when a profile matched.

**Runtime-option cache invariant:** runtime sync options live in a separate
`nvmtl_runtime_options` struct and are never included in `nvmtl_profile_tag()`.
A matched profile that sets only runtime options has `runtime_only = 1` and
produces the empty tag, so it uses the exact Item #32 SPIR-V/AIR cache names
and causes no shader cache churn. Adding or changing runtime options on an
existing compile profile also leaves that profile's tag unchanged
(`schema|name|unroll=` only).

## Recommended scoped preset

The current live `nvrm610.conf` enables all three sync flags globally (see
`docs/ITEM68-SYNC-AUDIT-AND-120HZ-BASELINE.md`). Keeping that file as-is and
adding the root-owned `/Library/GPUBundles/nvmtl/app-profiles.conf` below
gives strict cross-process sync only to camera, video-call, decoder and
compositor processes, while ordinary apps explicitly opt out of the global
stalls. Specific lines must precede the wildcard because the first match wins.

```
# Runtime-only profiles: empty cache tag, Item #32 shader cache names unchanged.
profile strict_sync surface_commit_wait=1 schedule_after_surface_writes=1
profile compositor surface_commit_wait=1 schedule_after_surface_writes=1 ws_wait_internal=1
profile relaxed surface_commit_wait=0 schedule_after_surface_writes=0 ws_wait_internal=0

# Camera / video-call / decode / capture processes (verify getprogname() names).
app FaceTime strict_sync
app Zoom strict_sync
app zoom.us strict_sync
app "Tencent Meeting" strict_sync
app wemeetapp strict_sync
app VTDecoderXPCService strict_sync
app Camera strict_sync
app "QuickTime Player" strict_sync

# Compositor keeps its internal-pass ordering; WindowServer is still excluded
# from surface_commit_wait by driver policy and only uses the other two flags.
app WindowServer compositor

# Everything else removes the global stalls.
app * relaxed
```

If the global flags are ever removed from `nvrm610.conf`, the same preset
still works: explicit `1` in `strict_sync`/`compositor` opts those processes
in and `relaxed`/the default remain off. Use `deny <process>` instead of
`relaxed` when a process should inherit the global config rather than force
`0`. Process names are the `getprogname()` base names; confirm the actual
names on the target login session before installing the file. The file must
be root-owned and not group/world-writable (see above).

## Offline gates

- `tests/test_nmplugin_app_profile.c` (ASan/UBSan): identity, target-vs-control
  scoping, wildcard/deny/first-match, option coverage in tags and file names,
  exact Item #32 default names, stale-schema and old-option invalidation,
  strict bounded parsing, runtime-option parsing/clamping, cache-tag
  invariance for runtime-only profiles, and the profile-vs-global precedence
  matrix (including deny and kill-switch/WindowServer guards).
- `tests/test_nmplugin_app_profile_wiring.py`: proves the driver reads the
  bounded root-owned file, applies the profile before the translator tag is
  built, passes the tag to the SPIR-V, AIR and Mesa key sites, and wires the
  once-per-process runtime resolvers into commits and sealing.
- `tests/test_nmplugin_surface_commit_wait.py` and
  `tests/test_nmplugin_refresh_surface_publish.py`: CPU-only regression
  harnesses for the commit-wait deadline/publication path and the surface
  publish/scheduling policy.
- `tests/test_nmplugin_video_decode_gate.c` and
  `tests/test_nmplugin_nmxvt_registration.py`: truth table for the unified
  `NVMTL_VCNVT`/`NVMTL_VCN_VT`/`NMXVT`/`PHXVCNVT_REAL` enable gate.

## Not established by this work

- No app was launched and no live GPU work was done for this change. The
  runtime effect of a scoped profile, the first-launch recompile after
  assigning one, and cache hit/miss timing have not been measured; Stage 2
  must run the live A/B comparison.
- No hardware trial, kext install, live bundle replacement, EFI/NVRAM change,
  reboot or push was done.
