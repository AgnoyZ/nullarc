# Item #47 — opt-in 10-bit SDR and the HDR10 boundary (DCN 3.1.4 / 780M)

This document records the **verified panel boundary**, the **live eDP stream state**, and the
default-off opt-in 30-bit SDR path added to `PhxAMDFB`. It deliberately does **not** claim
HDR10: the panel's EDID carries no HDR metadata, and nothing here sends PQ/BT.2020 metadata.

## Status

- **Offline compile-verified** and **CPU unit-tested** under ASan/UBSan (44/44 host C++ tests).
- **Not installed, not live-tested** in this stage: no kext install, no AuxKC rebuild, no
  reboot. The only live operations were read-only MMIO/`ioreg` reads.
- Default (`debug.phxfb_10bit == 0`, no boot-arg) is behaviorally identical to `origin/main`:
  `getPixelFormats()` returns only `IO32BitDirectPixels`, `maxDepthIndex = 0`, depth 1 is
  rejected, and no DCN register is written by the new code.

## Panel boundary (CSOT MNG007DA1-J)

From the raw EDID (Stage 1 audit, `STAGE1-PANEL-EDID-AND-DCN-AUDIT.md`):

| Fact | Value |
|---|---|
| Identity | CSOT MNG007DA1-J, 16.0″ 2560×1600, eDP/DisplayPort |
| EDID | 1.4, 128 B, **0 extension blocks** |
| Declared color depth | 10 bits/component (byte `0x14 = 0xB5`, bits[6:4]=`011`) |
| Colorimetry | sRGB primaries; no BT.2020 |
| Native timing | 552.9216 MHz, 2720×1694 totals, 2560×1600@120 Hz |
| HDR10 | **Unsupported**: no CTA-861/DisplayID, no HDR Static Metadata, no PQ/HLG, no luminance metadata |
| Native 10-bit vs 8-bit+FRC | Still open; EDID cannot distinguish. A gradient/banding test is the only way to settle it |

HDR10 would additionally require CTA-861 HDR static metadata over the link, DPCD HDR EOTF
capability, a BT.2020/PQ pipeline, and OS EDR plumbing. None of those exist here, so the AGDC
K5 link keeps `dynamicRange = 1` (SDR) and `colorimetry = 1`; the driver never claims HDR10.

## Live eDP stream probe (read-only, 2026-12-13/14)

Read via a prebuilt `phxctl`-style MMIO reader (`BAR5` mapping, dword offsets) with **zero
register writes**. DCN 3.1.4 absolute offsets include the segment bases.

| Register | Offset | Live value (hex) | Meaning |
|---|---|---|---|
| `DP0_DP_LINK_CNTL` | `0x55c8` | `0x00000110` | link trained (bit 4) + status (bit 8) |
| `DP0_DP_PIXEL_FORMAT` | `0x55c9` | `0x02000000` | RGB (`DP_PIXEL_ENCODING=0`), `DP_COMPONENT_DEPTH=2` → **10 bpc** |
| `DP0_DP_MSA_COLORIMETRY` | `0x55ca` | `0x40000000` | `MSA_MISC0=0x40`, bits[7:5]=`010` → **10 bpc RGB** |
| `DP0_DP_CONFIG` | `0x55cb` | `0x00000003` | `DP_UDI_LANES` field = `0b11` (lane-count field; no authoritative lane semantics) |
| `DP0_DP_VID_STREAM_CNTL` | `0x55cc` | `0x00010201` | stream enable (bit 0) + status (bit 16) |
| `DP0_DP_STEER_FIFO` | `0x55cd` | `0x3f000000` | steer FIFO count |
| `DP0_DP_MSA_MISC` | `0x55ce` | `0x00000000` | MSA misc secondary |
| `DP0_DP_DPHY_INTERNAL_CTRL` | `0x55cf` | `0x00000001` | DPHY internal control |
| `FMT0_FMT_BIT_DEPTH_CONTROL` | `0x4d01` | `0x00000000` | no truncation, no spatial/temporal dither |
| `HUBP0_DCSURF_SURFACE_CONFIG` | `0x3aa5` | `0x00000008` | surface format 8 = ARGB8888 |
| `CNVC_CFG0_CNVC_SURFACE_PIXEL_FORMAT` | `0x418f` | `0x00000008` | ARGB8888 |
| `PHYPLLA_PIXCLK_RESYNC_CNTL` | `0x0100` | `0x00000000` | DCCG deep-color field [5:4] = 0 |
| `DIG0_DIG_FE_CNTL` | `0x554b` | `0x01000000` | symbollock clock on |
| `DIG0_HDMI_CONTROL` | `0x5554` | `0x00010011` | HDMI deep-color off (unused for eDP) |

**Verdict:** the GOP-trained live eDP stream encoder is already **10 bpc RGB with the stream
enabled at 2560×1600@120 Hz**, while the framebuffer scans out **8-bit ARGB8888**. The live
panel therefore supports **10 bpc at 120 Hz** — no 60 Hz downgrade is required, and this is
proven by the powered-on link itself, not by a bandwidth assumption.

The exact DP link rate and lane count are **not exposed in DCN MMIO**; reading DPCD over AUX
requires programming AUX command registers, which this stage forbids. That is why the
eligibility gate trusts the already-trained stream rather than a computed link budget.

## Bandwidth guard (pure C++)

`phx::dc314::deepColorFitsLink(pixelClockHz, bpc, linkRateMbps, laneCount)` compares payload
`pclk × bpc × 3` against effective 8b/10b capacity `linkRateMbps × 1e6 × lanes × 8/10`, with a
95 % comfort ceiling; `deepColorFitsLinkHard` uses the hard 100 % ceiling. At 552.9216 MHz:

| bpc | Payload | 4×HBR2 (17.28 Gbps) | 4×HBR3 (25.92 Gbps) |
|---|---|---|---|
| 8 | 13.270 Gbps | 76.8 % ✓ | 51.2 % ✓ |
| 10 | 16.588 Gbps | 96.0 % (hard-fit, over 95 % comfort) | 64.0 % ✓ |
| 12 | 19.905 Gbps | 115.2 % ✗ | 76.8 % ✓ |

The helper is unit-tested and available, but the live gate does not reject a timing on an
assumed link rate: it verifies the running stream encoder instead. (Stage 1's bandwidth table
mixed payload and encoded rates; the erratum there gives the corrected numbers.)

## What was implemented

Pure C++ (also compiled by the host tests):

- `src/amd/phx_dcn314_deepcolor.h` — DCN 3.1.4 encodings (`MSA_MISC0` 10 bpc = `0x40`,
  `DP_COMPONENT_DEPTH` 10 bpc = 2, `DCN` format 10 = ARGB2101010, DCCG deep-color 1), the
  bandwidth guard, a `DeepColorState` snapshot, `planTenBit()` (verifies DP already 10 bpc RGB,
  stream on, surface format valid; emits exact FMT/DCCG writes and optional HUBP/CNVC writes),
  `applyPlan()`, and `restoreState()` restoring every captured register bit-for-bit.
- `src/phxaccel/accel/phxfb_10bit.h` — depth table, 30-bit masks
  (`R=0x3FF00000`, `G=0x000FFC00`, `B=0x000003FF`, `A=0xC0000000`), and CPU-copy modes
  (`kCopyAsIs`, `kNarrow10To8`, `kExpand8To10`, `kRefuse`) with exact 10↔8 conversions.

Kext integration:

- `phxfb.cpp` — gate `debug.phxfb_10bit` (default 0, also `-phxfb10bit` /
  `phxfb10bit=1` at boot); when the gate is on **and** the live stream verifies 10 bpc RGB,
  depth 1 (`kIO30BitDirectPixels`) is advertised with `maxDepthIndex = 1`. `setDisplayMode`
  applies FMT/DCCG (and HUBP/CNVC when no zero-copy frame owns them) atomically under the
  existing lock, publishes `IOFBGammaWidth = 10`, and restores the exact prior state when depth
  returns to 0 or the mode change fails. IORegistry: `PhxFB10BitGate`, `PhxFB10BitEligible`,
  `PhxFB30BitActive`, `PhxFB10BitRefusal`.
- `nvrm-agdc-k5.h` / `phxagdc.cpp` — K5 `bitsPerColorComponent` is `0x0002` (8 bpc) or
  `0x0004` (10 bpc); SDR `dynamicRange = 1` and `colorimetry = 1` unchanged.
- `nvrm-accel.cpp` / `nvrm_vram_abi.h` — the scanout request carries the active depth. At
  depth 8 a 10-bit `l10r` surface is still narrowed exactly as before; at depth 10 `l10r` is
  preserved and 8-bit BGRA is expanded, with SSE/wide paths disabled when expanding.
- `phx_dcn_handoff.h` / `phx_zc_async.h` — scaled HiDPI keying accepts `l10r` alongside BGRA
  so the #29 scaled session and the #46 cursor keep working with a 10-bit backing.
- `tests/test_phx_10bit_sdr.cpp` (+ `Makefile`) — bandwidth, encodings, live-value decoding,
  apply/restore exactness, refusal reasons, K5 bpc, depth table, zero-copy/scaled paths, and
  CPU-copy conversions, all under ASan/UBSan.

## Usage and rollback

```sh
# boot-arg (persistent): add to boot-args, reboot
sudo nvram boot-args="... -phxfb10bit"

# or ask the kernel to offer 30-bit once the live stream verifies 10 bpc
sudo sysctl debug.phxfb_10bit=1

# observe
ioreg -rn PhxAMDFB | grep -E 'PhxFB10Bit|PhxFB30Bit'
```

Rollback: set the display to an 8-bit depth first, then `debug.phxfb_10bit=0`; the sysctl
refuses (`EAGAIN`) while a 30-bit depth is still committed because the OS still holds a 30-bit
surface. Alternatively remove `-phxfb10bit` and reboot. The 8-bit path is the default and is
unchanged.

## Tests

- `make` host suite: **44/44 C++ test binaries pass**, including
  `test_phx_10bit_sdr`, `test_phx_dcn_zerocopy`, `test_phx_zc_async`, and
  `test_phx_dcn_cursor`.
- `tests/test_build34_present_copy.py` (production-code extraction harness) passes with the new
  copy-mode API.
- Ten unrelated Python tests fail identically on a clean `origin/main` worktree (environmental:
  missing generated sources / stale drift checks); they are not regressions from this change.