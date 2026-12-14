# NVMTL per-application compile profiles

Status: implemented on `AgnoyZ/item34-app-profiles` (offline-validated; no
hardware run, no live cache benchmark).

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
  state itself. Only `unroll` is therefore exposed; adding another option
  requires the same evidence.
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
profile <name> [unroll=0|1]...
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

Precedence: an explicit environment variable, or a switch already set by
`nvrm610.conf`, wins. A profile only fills a switch that is still unset; the
cache tag is derived from the options that are actually in effect.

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

## Offline gates

- `tests/test_nmplugin_app_profile.c` (ASan/UBSan): identity, target-vs-control
  scoping, wildcard/deny/first-match, option coverage in tags and file names,
  exact Item #32 default names, stale-schema and old-option invalidation, and
  strict bounded parsing.
- `tests/test_nmplugin_app_profile_wiring.py`: proves the driver reads the
  bounded root-owned file, applies the profile before the translator tag is
  built, and passes the tag to the SPIR-V, AIR and Mesa key sites.

## Not established by this work

- No app was launched and no live GPU work was done. The runtime effect of a
  profile, the first-launch recompile after assigning one, and cache hit/miss
  timing have not been measured.
- No hardware trial, kext install, EFI/NVRAM change, reboot or push was done.
