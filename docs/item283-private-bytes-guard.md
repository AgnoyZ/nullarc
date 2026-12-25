# Item 283 — Private `newBufferWithBytes` native-backing guard (offline)

- **Scope:** offline source audit, minimal fail-closed fix in `src/nmplugin/NVMTLDevice.m`, and
  offline source-contract/model tests with no hardware probe, no GPU submission, no Metal device,
  no deployment, no EFI/NVRAM/sysctl/driver operation, no reboot.
- **Input:** Item 281 private-mirror hardening audit findings (local report, not part of this
  repository), Item 275 A-authoritative G2 Private mirror contract
  (`docs/item275-private-buffer-g2-safety-audit.md`), and current `origin/main` (`d446d87`).
- **Frozen policy kept:** `NVMTL_RENDER_G2_PRIVATE_BUF` exact-`"1"` default-OFF, G2 Private
  mirror required for Private G2 slots, `NVMTL_AIR_COMPILER_GFX_TEX_EXT` exact-`"1"` default-OFF,
  `kKextBuild = 36`, Wave32 compute interlock, native writes refused. P3 cannot unlock G2.
- **No live acceptance claim:** this is CPU/offline evidence only.

## 1. Audit of the current Private creation paths

| Path | Behavior | Assessment |
|---|---|---|
| `newBufferWithLength:options:` with Private (no bytes) | P3 on selects `P3_PRIVATE`; P3 off + G2 gate on selects the dedicated `G2_PRIVATE_MIRROR`; otherwise `NONE`. | Correctly gated and independent branches; P3 backing is never a G2 private mirror, so G2 refuses it fail-closed. |
| `newBufferWithBytes:length:options:` with Private (pre-fix) | Temporarily converts storage to Shared, sets `gNoNativeBuf = 1` **only when P3 is off**, calls `newBufferWithLength:`, copies through `b.contents`, then restores `_storage = Private`. | **Defect:** with `NVMTL_COMPUTE_P3` on, `gNoNativeBuf` stays 0; the Shared branch in `newBufferWithLength:` then allocates a stray `SHARED_NATIVE` `_nativeBuf` before `_storage` is restored to Private. The result is a Private buffer with a generic Shared VMID-B backing and non-NULL `contents`, not an A-authoritative G2 private mirror. |
| `newBufferWithBytesNoCopy:length:options:` with Private/Memoryless | Returns `nil` and logs refusal. | Already fail-closed; unchanged. |
| Heap `newBufferWithLength:options:` sub-allocation | Sets `gNoNativeBuf = 1` around the device call. | Already staged; unchanged. |

The G2 runtime requires the G2 private mirror (`nvmtl_vk_native_buf_g2_private_mirror()`), so even
the stray Shared backing is not G2-admitted. However, its `contents` is exposed as the B mapping,
and its initialization uploads bytes into B after B was seeded from uninitialized A, violating the
Private/A-authoritative invariants and relying on P3 selection. That combination is refused.

## 2. Minimal fail-closed fix

In `newBufferWithBytes:length:options:`, replace the P3-conditional suppression with an
unconditional one:

```objc
if (priv) gNoNativeBuf = 1;
```

Before the call to `newBufferWithLength:`, for **any** Private storage (`Shared`, `Managed`, and
`Private` paths are otherwise unchanged), and restored after. Consequences:

- Precedence: `P3_PRIVATE` only exists on the length path; `G2_PRIVATE_MIRROR` only exists on the
  length path when P3 is off and the G2 private gate is on; `SHARED_NATIVE` only exists for Shared.
- Private bytes never receive a `SHARED_NATIVE`, `P3_PRIVATE` or `G2_PRIVATE_MIRROR` backing; the
  buffer stays staged in RADV memory (`NONE`), the bytes are copied into authoritative A, and
  `contents` never advertises a mirror.
- G2 validates the Private slot as mirror-absent and refuses it fail-closed (`mask=0x10`), leaving
  RADV fallback intact.
- P3 on/off no longer changes the Private bytes path; `newBufferWithBytes` does not consult P3 or
  the G2 private gate.
- Shared and Managed bytes behavior is preserved, including shadow upload (`didModifyRange:`) for
  Managed and the generic Shared VMID-B path when a native opt-in is active.

Supporting a Private-from-bytes G2 mirror in the future would require internally seeding A from the
caller bytes **before** creating B (never uploading through `contents`, which is NULL for G2
mirrors); that is deliberately not implemented here.

## 3. Backing identity and initialization invariants

Backing identities pinned by the offline model (`tests/test_item283_private_bytes_guard.py`):

| Identity | Meaning |
|---|---|
| `NONE` | Staged RADV backing, no VMID-B `_nativeBuf`. |
| `SHARED_NATIVE` | Generic Shared VMID-B zero-copy backing (`build/contents` on B). |
| `P3_PRIVATE` | Compute-P3 Private VMID-B backing; not a G2 private mirror. |
| `G2_PRIVATE_MIRROR` | A-authoritative G2 Private A->B mirror; `contents` NULL. |

Invariants checked over P3 on/off x Shared/Managed/Private:

- Private bytes: final storage Private, backing `NONE`, no `G2_PRIVATE_MIRROR`, no `b_value`,
  payload copied to A (`CONTENTS_A_MAP`), `gNoNativeBuf` restored, G2 admission =
  `mirror_absent`; with NULL payload A is zero-filled and still no native backing.
- Shared bytes: normal Shared path preserved; any native opt-in uses `SHARED_NATIVE` (never
  `G2_PRIVATE_MIRROR` or `P3_PRIVATE`); without any opts it stays staged `NONE`.
- Managed bytes: normal Managed shadow path preserved (payload in shadow, `didModifyRange:`
  performed); `NVMTL_MANAGED_SYSMEM` path copied to A; no G2/P3 backing in either case.
- Length path: Private + P3 on -> `P3_PRIVATE` (no G2 mirror, G2 refuses); Private + P3 off + G2
  gate on -> `G2_PRIVATE_MIRROR` (`CLEAN`, A and B zero-seeded, contents NULL); Shared ->
  `SHARED_NATIVE`; Managed -> `NONE`.
- A pre-fix model variant reproduces the P3 stray `SHARED_NATIVE` backing and shows the fixed
  guard removes it.

## 4. Offline verification

Run with conservative CPU priority:

- `nice -n 15 make -j2 test-item283-private-bytes-guard`
- `nice -n 15 make -j2 test-item275-g2-private-buffer`
- `nice -n 15 make -j2 check-wave18c`
- `nice -n 15 make -j2 check-nmplugin-compile` and the G2/ObjC contract scripts
- `nice -n 15 python3 -B .github/scripts/privacy_audit.py --self-test` and the full/diff audits

This work performed no hardware probes, no GPU/sampling changes, and no driver/kext/system/EFI/NVRAM/sysctl writes or external scans.
