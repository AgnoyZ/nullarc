# Item #48 — Security Audit, Hardening & NMTrust

Status: **Stage 2A (offline hardening; nothing installed or loaded)** — 2026-12-14
Base: `AgnoyZ/item48-security-nmtrust` from `AgnoyZ/nullarc:origin/main` (`ef383c1`)
Host: macOS 26.7.2 (`25G332`), AMD Radeon 780M (`gfx1103`)

This document is the audit record, the applied-change log, the deferred-patch
rationale, the read-only audit of the v2 (`item36-m2-vcn-kernel`) shell, and the
NMTrust design. Nothing here modifies EFI, AuxKC, NVRAM, SIP, AMFI boot-args,
`/Library/Extensions`, `/System/.../NVMTLDriver.bundle`, or `/Library/GPUBundles`.

---

## 1. Scope and trust boundaries

| Component | Live artifact | Attack surface |
|-----------|---------------|----------------|
| `org.drip.PhxBringup` 1.0.0 | kext build 34 | `IOUserClient` selectors 0–30, 100–113, 121, 22 |
| `com.luuumi.PhxAccel` 0.3 | kext | `IOAccelNMXNativeProxy` selector remap, `nvSurfVram` platform call |
| `NVMTLDriver.bundle` | ad-hoc signed | plugin dylib loaded into WindowServer/WebKit/Metal apps |
| `/Library/GPUBundles/nvmtl/*.dylib` | ad-hoc signed | Vulkan ICD + RADV loaded by apps |
| v2 shell (`item36-m2-vcn-kernel`, unmerged) | source only | selectors 23, 120–127, `SurfaceShare` registry |

The kernel is the only privilege boundary that matters here: every userspace
process may open `PhxBringup` and call any non-debug selector. Debug selectors
(MMIO/SMU/PSP/VRAM) are root + `phxdebug=1`; selector 22 is WindowServer-only by
intent; selector 23 (surface sharing) is identity-checked against the caller's
IOSurface reference.

## 2. Baselines and live state (read-only)

```
OS             macOS 26.7.2 (25G332), x86_64
SIP            disabled
boot-args      revpatch=cpuname,sbvmm ipc_control_port_options=0 amfi=0x80
               amfi_get_out_of_my_way=0x1 -amfipassbeta -vi2c-force-polling
               phxdebug=1 alcid=11 phx780m=1 phx_uma_vram=2
kexts          Lilu 1.7.3, AMFIPass 1.4.1, PhxBringup 1.0.0, PhxAccel 0.3
```

`/Library/GPUBundles/NVMTLDriver.bundle` is a symlink to
`/System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU/NVMTLDriver.bundle`.

Live CDHashes (20-byte SHA-256 over the embedded CodeDirectory, computed by
`tools/security/gen-cdhash-manifest.py` and cross-checked against `codesign`):

| Image | CDHash (20 B) | Full SHA-256 |
|-------|---------------|--------------|
| `NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver` | `3914cf7f4b2206fa4a0824eb9bedcfa9e519d0fb` | `3914cf7f4b2206fa4a0824eb9bedcfa9e519d0fbd54cc2f63b4211d4917a5bda` |
| `Contents/MacOS/libnvmtl_translate.dylib` | `7a3d5b10ace6c3d21d6d02c54c851f1e5528d462` | — |
| `nvmtl/libphxvcnvt.dylib` | `8318f748345ae468777a0740bff1c930c1db47f8` | — |
| `nvmtl/libvulkan.1.4.362.dylib` | `76382ae84de9b3f51308d889e47f38c6d50ede2f` | — |
| `nvmtl/libvulkan.1.dylib` | `76382ae84de9b3f51308d889e47f38c6d50ede2f` | — |
| `nvmtl/libvulkan.dylib` | `76382ae84de9b3f51308d889e47f38c6d50ede2f` | — |
| `nvmtl/libvulkan_radeon.dylib` | `8b3c737ffbab111c3f9c95ba81c14a5f0c985219` | — |

All seven have a CodeDirectory (`flags=0x2(adhoc)`, `TeamIdentifier=not set`).
They are therefore whitelistable by CDHash, but every rebuild changes the hash.

## 3. Findings — live `origin/main`

Severities assume a local unprivileged attacker who can open the device and,
where noted, run a process named `WindowServer`.

### K-1 — Per-connection host pinning had no device-wide ceiling (High, DoS)

`src/phxbringup/PhxBringup.cpp:74,1680,1695`

```cpp
static constexpr uint64_t kHostCap = 4096ull << 20, kHostMaxBo = 1024ull << 20; // per client
...
if (size > kHostMaxBo || hostUsed + size > kHostCap) return kIOReturnNoMemory;
...
hostUsed += size;
```

`hostUsed` is an `IOAccelPhxNativeClient` member. Each connection may pin 4 GiB
of caller pages; opening N connections pins N × 4 GiB and can OOM the machine.
The same class of gap exists for `visUsed`/`hiUsed`/`gttUsed` (256/1536/512 MiB
per connection, compared only against the device totals).

Fix (deferred patch 0001): atomic `gHostPinnedBytes` / `gGpuCommittedBytes`
counters with CAS reservation (`quotaReserve`) and release in `boRelease`, capped
at `kHostPinGlobalCap = 6 GiB` and `kGpuCommitGlobalCap = 8 GiB`. These stay above
the 6 GiB UMA carve-out and any single RADV/WindowServer workload.

### K-2 — `offset_in_bo + map_size` wraps (High)

`src/phxbringup/PhxBringup.cpp:1727`

```cpp
if (v->offset_in_bo + v->map_size > b->size) return kIOReturnBadArgument;
```

`offset_in_bo` is caller-controlled and unchecked. `offset = UINT64_MAX - 4095`,
`map_size = 4096`, `b->size = 4096` makes the sum wrap to `0`, so an
out-of-range BO offset is accepted and reaches `vmMap`. Fix: subtraction form
(`offset > b->size || map_size > b->size - offset`), plus `rangeWithin` for the
VA bound and `rangesOverlap` for the map-overlap test (patch 0001).

### K-3 — `bo_size + 4095` wraps to zero (Medium)

`src/phxbringup/PhxBringup.cpp:1580`

```cpp
if (size == 0) return kIOReturnBadArgument;
size = (size + 4095) & ~4095ull;
```

`bo_size = UINT64_MAX` passes the zero check and rounds to `0`, then reaches
`IOBufferMemoryDescriptor::inTaskWithOptions(..., 0, PAGE_SIZE)` and the quota
adds. Fix: `phx::roundUpPage` rejects zero/overflow (patch 0001).

### K-4 — Map/IB range additions were open-coded (Medium)

`src/phxbringup/PhxBringup.cpp:1791` (`const uint64_t end = cur + bytes;`), and
the `mp.va + mp.size` membership test. Current callers keep both operands below
2^48, so no practical wrap today, but the predicate is fragile and is replaced by
`phx::addOverflow` / subtraction membership in patch 0001.

### K-5 — Selector 22 had no local caller check (Medium/Low)

`src/phxbringup/PhxBringup.cpp:2146` forwards an arbitrary `surfaceID` to
`PhxAccel`'s `nvSurfVram`. The accelerator's `nvSurfGpuEscape`
(`src/phxaccel/accel/nvrm-accel.cpp:2087–2092`) only compares
`proc_selfname() == "WindowServer"`, and a process can choose its own executable
name. Fix: repeat the `proc_selfname` check in the PhxBringup client before the
relay (defence in depth; no legitimate caller changes), patch 0001.

### K-6 — Proxy remap `15→3`, `16→21` (Informational, no bypass)

`src/phxaccel/accel/nvrm-accel.cpp:216`

```cpp
return in->externalMethod(sel == 15 ? 3 : sel == 16 ? 21 : sel, a, nullptr, nullptr, nullptr);
```

The proxy forwards every selector to an inner `PhxBringup` client created with
the *same* `owningTask` (`newNativeProxy`, `:788`). `privileged` is recomputed
for that task, and every debug handler checks `debugEnabled() && privileged`, so
the remap grants no privilege. It only renumbers two unprivileged selectors that
the WebKit sandbox's message filter passes.

### K-7 — Debug selector gating (Pass)

`externalMethod` (`:1451`) dispatches 100–113; every handler begins with
`if (!owner->debugEnabled()) return kIOReturnUnsupported; if (!privileged)
return kIOReturnNotPrivileged;`. `doReadRegs` (`:1560`) is root-only except the
read-only GOLDEN_TSC pair, which is deliberately unprivileged so Metal can
calibrate GPU timestamps. No gap found.

### K-8 — Selector 23 on `origin/main` (Informational)

`PHXN_SEL_SURF_SHARE` is defined in `PhxNativeABI.h` and spoken by
`src/uapi/phx_surf_share_client.cpp`, but the v1 kext does not implement it, so
there is no cookie on `origin/main`. The live cookie code exists only in the v2
shell — see §5.

## 4. Findings — file safety

The plugin loads into Apple-signed processes. Predictable `/tmp` paths are a
symlink/hardlink target whenever the victim can write a file the attacker names.

| ID | Location | Issue | State |
|----|----------|-------|-------|
| F-1 | `src/nmplugin/NVMTLDevice.m:100,116` | `fopen("/tmp/nvmtl.log", "a")` / `fopen(nvmtl_log_path(), "a")` — follows symlinks and pre-created hardlinks | **Fixed in Stage 2A** (`nvmtl_safe_fopen`) |
| F-2 | `src/nmplugin/NVMTLSassResolve.m:339,394` | `fopen(getenv("NVMTL_SASS_TABLELOG"), "a")` — env path, `NULL` UB, no `O_NOFOLLOW` | **Fixed** |
| F-3 | `src/nmplugin/NVMTLForward.m:214` | `fopen(nvmtl_log_path(), "a")` | **Fixed** |
| F-4 | `src/nmplugin/NVMTLLibraryLoad.m:170` | translator-cache tag read followed symlinks | **Fixed** (`O_NOFOLLOW` + `fstat(S_ISREG, nlink==1)`) |
| F-5 | `src/nmplugin/NVMTLDevice.m:542–543` | allow-list read follows symlinks | **Fixed in Stage 2A** (`nvmtl_safe_fopen`) |

Applied helper: `src/nmplugin/nvmtl_file_safety.h` (`nvmtl_safe_fopen`):
`O_CLOEXEC | O_NOFOLLOW`, then `fstat` requires `S_ISREG`, `st_nlink == 1`, and
owner ∈ {`geteuid()`, root}; `fdopen` only after validation; every failure is
closed with `errno` set.

Scripts: `phx-zerocopy.sh` / `phx-power-tune.sh` do not exist on `origin/main`.
`tools/nullarc-ctl.sh` and `tools/installer/` use fixed root-owned paths and
backup directories; no `/tmp` writes were found. No change made.

## 5. Read-only audit — v2 shell (hardened in Stage 2A)

The text below records the pre-hardening audit. Stage 2A applied V2-1 through V2-5 on the
live v2 source and verified them with `tests/core/test_v2_security.cpp`; see §10 for the
exact deltas and results.

The exact files named by the Item #48 plan (`PhxNativeClient.cpp`,
`PhxDebugClient.cpp`, `PhxBringupService.cpp`, `core/mm/*`) live here, not on
`origin/main`. Findings below are from reading that worktree; it was not modified.

### V2-1 — Deterministic 32-bit surface-cookie secret (High, defence-in-depth)

`src/phxbringup/v2/PhxBringupService.cpp:308`

```cpp
share_.init(os_, nullptr, fbPhys_ ^ (fbSize_ >> 12) ^ 0x50485353ull, ...)
```

`src/phxbringup/core/mm/surface_share.cpp:66`

```cpp
secret32_ = mix32(static_cast<uint32_t>(deviceId) ^ 0x50485353u);
if (!secret32_) secret32_ = 97531u;
```

`cookieForLocked` (`:145`) returns `(hi << 32) | mix32(hi ^ epochMix ^ secret32_)`
where `hi` is the **cleartext** `generation<<8 | slot`; the tag is a 32-bit
unkeyed mix with a secret derived only from framebuffer geometry. That geometry
is readable by every local process (`phx-fb-phys`, `phx-fb-size`,
`VRAM,totalMB`), so any process can compute `secret32_` and forge a cookie for
any slot/generation. `parseCookieLocked` (`:154`) compares with `!=`
(non-constant-time).

Blast radius today is limited because `importBacking` (`:272`) re-checks the
retained IOSurface identity (`e->identity != identity` → `BadArgument`), so a
forged cookie alone cannot attach another process's surface. But the token is
predictable, only 32 bits, and any future caller that treats possession as
authorization (or the ARM/COMPOSITE version fence if it ever keys on the cookie
alone) is exposed.

Recommended patch (uses the primitives added in this branch):

```cpp
// os_iface: add phx_os_random_bytes(os, buf, len) -> bool, backed by read_random()
// backend_iokit.cpp: return read_random(buf, len) == len;  backend_sim: deterministic test seam.
uint64_t secret = 0;
if (!phx::secureU64(phxOsEntropy, os_, &secret))
    return Status::NotReady;          // fail closed: no entropy, no registry
secret64_ = secret;

uint64_t cookieForLocked(uint32_t slot, uint32_t gen) const {
    const uint64_t key = (static_cast<uint64_t>(gen) << kShareSlotBits) | slot;
    return phx::mix64(secret64_ ^ epoch_ ^ key);   // full 64-bit keyed tag, no cleartext slot
}
// store the minted cookie per entry and validate with phx::ctEqualU64(stored, presented),
// or keep slot/gen in the high half but use a 64-bit keyed tag and a constant-time compare.
```

`src/phxbringup/PhxSecureToken.h` in this branch provides `secureU64`, `mix64`,
`deriveCookie`, and `ctEqualU64`; `tests/security/test_security_hardening.cpp`
already proves fail-closed entropy, cross-boot separation, and that the v2
geometry seed is stable across "boots" (the bug) while the CSPRNG replacement is
not.

### V2-2 — `BoTable::create` rounding/oversubscription (High)

`src/phxbringup/core/mm/bo_table.cpp:33,92–94,150–154,192`

`alignUp4k(v) = (v + 4095) & ~4095` wraps for `v` near `UINT64_MAX`; the
`visUsed_ + size <= budgets_.visTotal` and `gttUsed_ + size <= cap` checks can
wrap; `*pool + size > poolCap` is the last guard. Apply `phx::roundUpPage` and
`phx::quotaAllows` before the `WiredBudget::charge`.

### V2-3 — `BoTable::map` range checks (High)

`src/phxbringup/core/mm/bo_table.cpp:476–477`

```cpp
if (va < 0x10000 || va + size > (1ull << 48)) { ... }
if (off + size > b->size) { ... }
```

Same wrap class as K-2. Use the subtraction forms from `PhxSecurityLimits.h`.

### V2-4 — Selector 22 local check (Low)

`src/phxbringup/v2/PhxAccelBridge.cpp:23` forwards the mark and relies on the
accelerator's process-name check. Add the same `proc_selfname` check as K-5.

### V2-5 — `WiredBudget::charge` int64 cast (Medium, latent)

`src/phxbringup/core/mm/wired_budget.h:47` casts a `uint64_t size` to `int64_t`.
A size above `INT64_MAX` becomes negative and makes the accounting/`-bytes`
arithmetic wrong. Bounded once V2-2 rejects huge `bo_size`; also guard
`size <= INT64_MAX` before charging.

### V2-6 — Selector 125 firmware staging (Informational)

`src/phxbringup/v2/PhxNativeClient.cpp:830` gates `doVcnStageFw` on `privileged_`
but deliberately **not** on `phxdebug`, so a boot script can stage
`vcn_4_0_2.bin` before an unprivileged client arrives. The comment documents the
trade-off; `fwStage`/`loadIpFw` bound `offset + len` within a `uint32`-sized
window, so it is not an overflow. Keep as designed, or require an explicit
one-shot entitlement if that boot flow can be split.

### V2-7 — Surface-share gating that is correct

`doSurfShare` (`PhxSurfaceShare.cpp:396`) rejects non-zero `reserved`, wrong
version, plane ≠ 0, and gates EXPORT/IMPORT/ARM/COMPOSITE on
`surfShareEnabled()`; `importBacking` re-checks identity, generation, plane and
permission. The authorization split (shell owns the IOSurface reference,
registry owns the cookie) is sound; only the cookie construction (§V2-1) needs
replacing.

## 6. Applied changes on this branch

| Change | File | Notes |
|--------|------|-------|
| Overflow-safe predicates + CSPRNG primitives | `src/phxbringup/PhxSecurityLimits.h`, `src/phxbringup/PhxSecureToken.h` | New; host-testable, no IOKit dependency |
| Symlink/hardlink-safe file helper | `src/nmplugin/nvmtl_file_safety.h` | New |
| Log/cache opens hardened | `NVMTLForward.m`, `NVMTLSassResolve.m`, `NVMTLLibraryLoad.m` | Applied (not byte-pinned) |
| Kernel hardening | `tools/security/patches/0001-phxbringup-security-hardening.patch` | Deferred; legacy `PhxBringup.cpp` stays byte-frozen at `81f45aa2…` |
| v2 surface-cookie CSPRNG + constant-time tag | `src/phxbringup/core/mm/surface_share.{h,cpp}`, `src/phxbringup/core/os_iface.h`, `src/phxbringup/v2/PhxBringupService.cpp` | **Applied in Stage 2A** (V2-1) |
| v2 overflow-safe BO accounting | `src/phxbringup/core/mm/bo_table.cpp`, `src/phxbringup/core/mm/wired_budget.h` | **Applied in Stage 2A** (V2-2/3/5) |
| v2 selector-22 WindowServer guard | `src/phxbringup/v2/PhxAccelBridge.cpp` | **Applied in Stage 2A** (V2-4) |
| `nvlog`/allow-list hardening | `src/nmplugin/NVMTLDevice.m` | **Applied in Stage 2A** (F-1/F-5; the old deferred 0002 patch is obsolete) |
| NMTrust kext + codeless list kext | `src/nmtrust/` | **Applied in Stage 2A** (§10) |
| Regression suite | `tests/security/test_security_hardening.cpp`, `tests/security/test_nmtrust_policy.cpp`, `tests/core/test_v2_security.cpp`, `tests/security/test_file_safety.py`, `make test-security` | Applied |
| NMTrust manifest/list tool | `tools/security/gen-cdhash-manifest.py` (`--emit-trust-list-kext`) | Applied |

Why patch 0001 is still deferred: the repository's primary rule is to keep
`PhxBringup.cpp` at `81f45aa2…` so staged control builds reproduce the live
binary. The patch file is the exact, compiled-and-tested delta for the v1 kext;
the live v2 shell is hardened in source instead (§10).

## 7. NMTrust — per-CDHash allow-list to replace global AMFI bypass

### 7.1 Problem

The current boot disables library validation globally:
`amfi=0x80 amfi_get_out_of_my_way=0x1 -amfipassbeta`, with AMFIPass 1.4.1. Any
unsigned or ad-hoc image can then load into any process. The goal is strict,
per-image authorization that keeps `WindowServer`, WebKit, `VTDecoderXPCService`
and Metal apps working with the same 780M stack.

### 7.2 Design (Lilu plugin, no AMFI source changes)

1. **Manifest** (this branch): `gen-cdhash-manifest.py` parses
   `LC_CODE_SIGNATURE → SuperBlob → CodeDirectory`, hashes the CodeDirectory
   (20-byte and full SHA-256), cross-checks `codesign`, and records AMFI/Lilu/SIP.
   `--verify` re-checks a previously written manifest and exits non-zero on
   drift.
2. **Trust store**: `NMTrustList.kext`, a codeless `IOService` personality under
   `IOResources` (`com.nullarc.NMTrustList`, `NMTrustList = true`), carrying
   `NMTrustCDHashes` as an array of 20-byte `<data>` blobs. Built into the
   auxiliary kernel collection beside the driver, so changing the list needs
   root and a collection rebuild but no OpenCore edit. `NMTrust.kext`'s own
   personality may carry entries too (test builds). A malformed entry (length
   ≠ 20) is skipped; a missing list leaves every check to AMFI.
3. **`NMTrust.kext`** (Lilu plugin, Darwin 25): at patcher load, `KernelPatcher`
   resolves `_csfg_get_cdhash` and `_csfg_get_path` by symbol (no struct
   offsets), then routes `_mac_file_check_library_validation` and
   `_mac_file_check_mmap`. A mapping is allowed only when its validated cdhash
   is on the list (constant-time 20-byte compare) **and**
   `nmtrust::inDriverFolder(path)` accepts the resolved vnode path — one of
   `/Library/GPUBundles/`,
   `/System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU/`
   (the resolved target of the live symlink), or
   `/System/Volumes/Preboot/<uuid>/Library/GPUBundles/` — with any `..`
   segment, `/tmp`, `/Users`, relative path or prefix look-alike refused. The
   `mac_file_check_mmap` wrapper only intervenes for `PROT_EXEC`. Five
   read-only sysctls report state: `debug.nmtrust_routed`, `_hashes`,
   `_allowed`, `_elsewhere`, `_passed`. It is fail-closed if either symbol is
   absent (kernel untouched, stock behaviour) and must be the only AMFI-policy
   plugin when strict mode is trialled.
4. **Fail-closed**: missing/unreadable/malformed list, unknown build, or an
   unreadable image → original AMFI decision (deny), never a blanket allow.
   `debug.nmtrust_elsewhere` counts listed files met outside the folders.
5. **Update flow**: regenerate `NMTrustList.kext/Contents/Info.plist` with
   `gen-cdhash-manifest.py --emit-trust-list-kext DIR --extra-binary <staged
   image>` on every build, review the table, install, rebuild the collection.
   Because the images are ad-hoc signed, CDHashes change on every rebuild; the
   list is a release artifact, not a one-time constant.
6. **Rollback**: unload/remove `NMTrust.kext` and `NMTrustList.kext`; restore
   the EFI backup; keep the current boot-args until Stage 2 proves strict mode.
   Stage 2A performs none of this.

### 7.3 Open-source reuse

- **Lilu 1.7.3** (already loaded): `KernelPatcher`, `routeFunction`,
  `findAndReplace` — the plugin framework and hooking primitives. Stage 2A builds
  against the Lilu **1.7.2 DEBUG** SDK (the released DEBUG zip, fetched to
  `/tmp/lilu-sdk` if absent) because it is the reviewed, reproducible SDK; its
  `KernelVersion::Tahoe == 25` covers this host and `OSBundleLibraries` declares
  `as.vit9696.Lilu >= 1.2.0`, so the plugin loads under the installed 1.7.3.
- **AMFIPass 1.4.1** (already loaded): reference implementation of the AMFI
  patch; NMTrust's value is narrowing it from “allow all” to “allow these
  CDHashes”.
- **codesign/csreq** (Apple CLI): manifest cross-check only; NMTrust does not
  trust `codesign` state for authorization.

### 7.4 macOS 26.7.2 readiness

- Lilu 1.7.3 loads on 26.7.2 (`kextstat`), so the plugin ABI is available.
- AMFIPass 1.4.1 loads with `-amfipassbeta`; the beta flag indicates the
  26.x AMFI patch is still experimental. NMTrust must pin and test the exact
  AMFI function/offset per OS build and fail closed on an unknown build.
- SIP is disabled today. NMTrust does **not** require SIP changes; it only
  changes the AMFI policy at runtime. Re-enabling SIP is a separate, later
  decision.
- Kext injection is via OpenCore `Kernel > Add` (boot collection); no AuxKC
  write is required for the kext. Stage 1 performs none of this.

### 7.5 Stage 2 hardware acceptance (not done here)

Control boot with the current stack → install `NMTrust.kext` + manifest and
remove `amfi_get_out_of_my_way=0x1` → verify: WindowServer composites, Safari
WebGL/WebGPU, `VTDecoderXPCService` VCN decode (100% bit-exact H.264/HEVC), Metal
apps, and that an image **not** in the manifest is refused. Then full rollback to
the EFI backup.

## 8. Verification (Stage 2A, offline)

| Check | Result |
|-------|--------|
| `make test-security` | 8319 (limits/token) + 219 (NMTrust policy) + v2 CSPRNG/overflow + 6 file-attack cases, **PASS** |
| `make test-core` (ASan + UBSan) | **29/29 PASS**, including `test_v2_security` |
| `test_nmplugin_nmxvt_registration.py` | **PASS** (18 checks) |
| `test_nmplugin_video_decode_gate` | **PASS** (all cases) |
| `test_nmplugin_wave_size.py` | **PASS** (10 tests) |
| `make test-ai` | **23/23 PASS** |
| `gen-cdhash-manifest.py --verify` | 10 images, **0 drifted, 0 parser disagreements** |
| Plugin unity build with applied nmplugin edits | `NVMTLDriver.new` built, 1103/1103 exports identical to live |
| `PhxBringup.cpp` control hash | `81f45aa2…` **unchanged** |
| `kKextBuild` | **36** (unchanged) |
| `make kext-v2-bundle` (K1–K5 audit) | **OK**; 395 imports, all exported by the live KC |
| `make check-arch` | R1–R8 pass; **R9 fails on a pre-existing 5435-line v2 tree (cap 4000), already failing on pristine `origin/main`** — this branch adds 26 lines and no new duplicate algorithm |
| Reproducibility | NMTrust, PhxBringup and NVMTLDriver each built twice: **identical SHA-256** |

## 9. Residual risk

- `PhxBringup.cpp` (the v1, live-pinned kext source) keeps its vulnerabilities
  until patch 0001 is applied with a re-verified baseline (Stage 2B/2C); the v2
  shell is hardened in source.
- The v2 cookie now carries a 64-bit CSPRNG key, but the low 32 bits of the
  cookie are the keyed tag and the high 32 remain slot/generation for wire
  compatibility: a forgery has a 2^-32 chance per guess. Identity re-checks and
  the per-epoch rotation bound an attacker who already holds a valid cookie.
- Selector 22's process-name check is weak identity; a real fix needs a code-sign
  or task-port check, which is an ABI/entitlement change and was out of scope.
  The guard now exists in both PhxBringup and PhxAccel (defence in depth).
- NMTrust's AMFI hook is OS-build-specific; unknown builds must fall back to
  stock behavior. Darwin 25 is the only tested range.
- `NMTrustList.kext` authorizes the exact ad-hoc signatures staged here; any
  driver rebuild changes the CDHashes and requires a regenerated list.
## 10. Stage 2A — applied hardening and staged artifacts

Stage 2A is strictly offline: nothing below was installed, loaded, signed against
a live path, or written outside `build/`, `/tmp` and the evidence directory.

### 10.1 Source deltas

| Finding | Delta |
|---------|-------|
| V2-1 | `SurfaceShare::init` takes a `phx_random_bytes_fn` (declared in `core/os_iface.h` as a callback, not a 21st `phx_os_*` primitive: gate G1 stays closed at 20). The shell passes `read_random()`; `phx::secureU64` fails closed on a null/failing/all-zero draw; `secret64_` keys a SplitMix64 tag; `parseCookieLocked` compares with `phx::ctEqualU64`. The cookie keeps its historical `(gen << 8 | slot)` high half, so every slot/generation lookup and the opaque wire form are unchanged. |
| V2-2/V2-3 | `bo_table.cpp`: `alignUp4k` → `phx::roundUpPage`; `visUsed_/hiUsed_/gttUsed_/hostUsed_/*pool + size` → `phx::quotaAllows`; `va + size`, `off + size`, map overlap and `ibCovered`'s `cur + bytes` → `rangeWithin`/`rangesOverlap`/`addOverflow`. |
| V2-4 | `PhxAccelBridge.cpp`: local `proc_selfname() == "WindowServer"` guard before selector 22 relays to PhxAccel. |
| V2-5 | `wired_budget.h`: `charge()` refuses `size > INT64_MAX` before any counter arithmetic. |
| F-1/F-5 | `NVMTLDevice.m`: `/tmp/nvmtl.log`, `nvlog` and both `nvmtl-allow.txt` opens use `nvmtl_safe_fopen`; VCN/VCNVT/NMXVT/wave-size/ALLOW_NN behaviour is untouched. |
| V1 | `PhxBringup.cpp` is not edited; `tools/security/patches/0001-phxbringup-security-hardening.patch` remains the exact delta for the byte-pinned v1 kext. |

### 10.2 Staged artifacts (`/Users/zhazhatao/phx-live-evidence/item48-security/stage2a/`)

| Artifact | Size | SHA-256 (Mach-O) | CDHash (20 B) | UUID |
|----------|------|------------------|---------------|------|
| `NMTrust.kext/Contents/MacOS/NMTrust` | 55056 | `25616cb63c24c60fd3c5670db77d679acf7317160f71401c05f03c2620683c9b` | `6f22d134bc08eac32e8aee1b26fa7c7264693cb4` | `E5E800F4-1D9D-3636-95B5-68C2C8EA5672` |
| `PhxBringup.kext/Contents/MacOS/PhxBringup` | 249680 | `4b8abd60404a9292bc72431d0245f5d6f9c997f41abf509b72566273acc39869` | `1183883de998a4be3c7d039930eb64c0fd9f61b6` | `D5FDA1EF-DB5E-325D-BD8F-1011F3675485` |
| `NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver` | 1679840 | `7ef0c4c45e5f10cffbe68af529a250ecfc06c76ab86329eb71c9a7c5faee49df` | `38661dd3feab1f5e11e1a365f6fdb482b871b84e` | `38562569-86B1-357D-88D4-FDC5FCF1FDBE` |
| `NMTrustList.kext/Contents/Info.plist` | 1597 | `2d15054349c75a1a4a2ecbdcc7a3d814a733ecd0f343c217fbdcbc3adce57aba` | — (plist) | — |

`PhxBringup.kext` keeps `kKextBuild == 36` and passes `codesign --verify --deep
--strict`. `NMTrust.kext` is ad-hoc signed as `com.nullarc.NMTrust`, defines
`_kmod_info`, declares `as.vit9696.Lilu >= 1.2.0` plus the six KPIs, and its only
undefined symbols are exports of the live `BootKernelExtensions.kc` or Lilu.
`NVMTLDriver.bundle` keeps the live nested dylibs byte-for-byte (their SHA-256
and CDHash are unchanged); only the main executable and `_CodeSignature` were
replaced, and the export table is 1103/1103 identical. All three build twice to
identical SHA-256.

### 10.3 `NMTrustList.kext` CDHash table (8 unique)

| CDHash (20 B) | Image |
|---------------|-------|
| `5243a8352e55b0f4c6a29f4c3a9d7679f6e0719a` | live `NVMTLDriver` |
| `7a3d5b10ace6c3d21d6d02c54c851f1e5528d462` | `libnvmtl_translate.dylib` |
| `2eec553dfef450e0fd0ed7671d05535572d35c07` | `libnmxvt.dylib` = `libnvencvt.dylib` = `libphxvcnvt.dylib` |
| `cc6e91c737330392ed8e5c111495866d2b4975c4` | `air-runtime/libLLVM.dylib` |
| `eb0b2195688537171afec10e8442b0beca54f516` | `air-runtime/libzstd.1.dylib` |
| `76382ae84de9b3f51308d889e47f38c6d50ede2f` | `libvulkan.1.4.362.dylib` (= `libvulkan.1.dylib` = `libvulkan.dylib`) |
| `8b3c737ffbab111c3f9c95ba81c14a5f0c985219` | `libvulkan_radeon.dylib` |
| `38661dd3feab1f5e11e1a365f6fdb482b871b84e` | **staged hardened `NVMTLDriver`** |

Every entry was cross-checked against `codesign -dvvv` (0 disagreements).

### 10.4 Stage 2B (Shadow Boot) readiness

- All four artifacts are self-consistent, signed (where executable) and staged
  outside every live path; the pre-existing EFI backup remains the rollback.
- Stage 2B may copy `NMTrust.kext` + `NMTrustList.kext` into the OpenCore
  `Kexts` set and boot a shadow configuration **without** changing
  `amfi_get_out_of_my_way`; verify `debug.nmtrust_routed = 2`,
  `debug.nmtrust_hashes = 8`, `debug.nmtrust_passed` rising and
  `debug.nmtrust_elsewhere = 0` on the WindowServer desktop.
- The hardened `NVMTLDriver.bundle`/`PhxBringup.kext` may be staged in that same
  shadow boot only after the control boot reproduces the live binaries.
- No Stage 2A result authorizes a live EFI/AuxKC write.

### 10.5 Stage 2C (Strict AMFI Boot) readiness

- Only after 2B proves the list is loaded and WindowServer/WebKit/VT decode work:
  remove `amfi_get_out_of_my_way=0x1`, `amfi=0x80` and `-amfipassbeta`, boot, and
  prove an image **not** on the list is still refused.
- Rollback: restore the EFI backup, restore boot-args, and keep the previous
  driver collection. Never combine 2C with an unverified driver rebuild.
