# Item 291 — SceneKit 1x snapshot pixel evidence & CPU-only RADV-control diff (offline)

- **Status:** offline implementation and offline-only tests. No Metal/GPU call, no live probe, no
  host state change, no driver rebuild, no gate enablement.
- **Gap addressed:** `tools/metal_realapp_scenekit_probe.m --live` previously counted a 1x snapshot
  as `snapshot_1x_ok` when `NSImage`/`TIFFRepresentation` was merely non-empty. That proved a
  snapshot object existed, not that its image content matched the RADV-control render.
- **Frozen invariants kept:** `NVMTL_RENDER_G2_PRIVATE_BUF`, `NVMTL_RENDER_G2_MANAGED_BUF`,
  `NVMTL_AIR_COMPILER_GFX_TEX_EXT`, `NVMTL_AIR_COMPILER_FC` and all other native gates remain
  default-OFF; 4x MSAA stays fail-closed (`0x400` no-resolve / `0x800` resolve, `mask=0x400` in the
  SceneKit live plan); `kKextBuild` stays `36`; the Wave32 compute interlock is untouched.

## 1. Probe snapshot export

`tools/metal_realapp_scenekit_probe.m` adds one explicit owner-supplied option:

```
--live --i-understand-live-gpu --frames 1 --snapshot-out PATH
```

- `--snapshot-out PATH` is **rejected (exit 2)** unless `--live` is also present, so `--dry-run`,
  `--self-test` and `--validate-source` remain `gpu_calls=0` and never touch the filesystem.
- With `--live` but without `--i-understand-live-gpu`, the existing refusal still exits `3` with
  `gpu_calls=0` and writes nothing.
- When the live loop takes the **frame-0 `SCNAntialiasingModeNone` (1x)** snapshot, that same
  `NSImage` is decoded through `NSBitmapImageRep` and written **atomically** (`writeToFile:atomically:YES`)
  as a PNG. Only frame 0 is exported; `--frames N` still runs the existing 1x+4x snapshot loop and
  keeps reporting `snapshot_1x_ok` / `snapshot_4x_ok`.
- The export refuses anything other than a square, 8-bit, non-planar, RGB/RGBA bitmap in a
  3-component color space whose pixel width/height is an integer multiple of `128` (`SCNP_DIM`,
  i.e. `128x128` at 1x backing scale; the actual width/height is reported for comparison). The live
  summary reports:
  `snapshot_out=... snapshot_saved_1x=1 snapshot_width=128 snapshot_height=128 snapshot_samples=4`.
- `tools/pixel_diff.py` accepts the resulting 8-bit RGB (color type 2) or RGBA (color type 6)
  non-interlaced PNG, including PNG filters 0..4 as emitted by ImageIO.

## 2. CPU-only deterministic comparison tool

`tools/pixel_diff.py` is a stdlib-only (`zlib`/`struct`) PNG decoder and pixel comparator with
CRC and stream validation, dimension/format checks, and per-channel LSB tolerance:

```
python3 -B tools/pixel_diff.py --reference RADV.png --candidate NATIVE.png --tolerance 1
```

- **Tolerance semantics:** a pixel is within tolerance when `max_c |candidate_c - reference_c| <= tolerance`
  across every compared channel (`RGB` 3 channels or `RGBA` 4 channels).
- **Output:** deterministic one-line summary with `status=PASS|FAIL`, `format`, `width`, `height`,
  `pixels`, `exact`, `within_tol`, `over_tol`, `tolerance`, `max_delta`, `channel_max`, and on failure
  `first_mismatch=x=.. y=.. ref=.. got=.. delta=..`. `--json` emits the same data as one sorted JSON
  object (no paths/timestamps/host data).
- **Exit codes:** `0` all pixels within tolerance (`PASS`), `1` over-tolerance mismatch (`FAIL`),
  `2` usage / IO / dimension mismatch / format mismatch / malformed or unsupported PNG (`ERROR`
  with `reason=...`).

## 3. Owner-gated verification runbook (NOT executed in this item)

Offline gate (run here):

```
nice -n 15 make -j2 test-item291-scenekit-pixel-diff
nice -n 15 make -j2 test-wave16-nm3 test-wave18b-scenekit
nice -n 15 make -j2 test-wave18c check-wave18c test-native-render-g2 test-native-render-g2-runtime
nice -n 15 python3 -B tools/nullarc_offline_ci.py --jobs 2
nice -n 15 python3 -B .github/scripts/privacy_audit.py
```

Live evidence collection (owner-approved host session only; one variable per fresh process; gates
default-OFF except the owner-approved native opt-in):

```
# 1) RADV control (default gates unset)
build/tools/metal_realapp_scenekit_probe --live --i-understand-live-gpu --frames 1 \
    --snapshot-out build/evidence/scenekit_1x_radv.png

# 2) Native opt-in run (owner-approved opt-in env only; keep G2 Private/Managed/GFX_TEX_EXT/FC default-OFF)
build/tools/metal_realapp_scenekit_probe --live --i-understand-live-gpu --frames 1 \
    --snapshot-out build/evidence/scenekit_1x_native.png

# 3) CPU-only pixel comparison (no Metal/GPU)
python3 -B tools/pixel_diff.py --reference build/evidence/scenekit_1x_radv.png \
    --candidate build/evidence/scenekit_1x_native.png --tolerance 1
```

Acceptance still requires the existing owner-side checks (`g2_native_draws >= 1`,
`g2_radv_fallbacks = 0`, `native_transport_failures = 0`, 4x MSAA `0x400`/`0x800` fail-closed, no
fault drift) plus `pixel_diff: status=PASS`. No live acceptance claim is made by this item.

## 4. Offline tests

`tests/test_item291_scenekit_pixel_diff.py` (run by `make test-item291-scenekit-pixel-diff` and
the `item291-scenekit-pixel-diff` offline CI suite) covers:

- exact pixel match (`tolerance=0`);
- within-tolerance deltas (per-channel, `max_delta <= tolerance`);
- over-tolerance failure with exact `first_mismatch`, counts and nonzero exit;
- dimension mismatch and format mismatch (RGBA8 vs RGB8) with explicit `reason=...`;
- malformed/unsupported PNG inputs (bad signature, truncated chunks, bad CRC, invalid zlib, wrong
  scanline length, bad filter, missing IEND, trailing bytes, wrong bit depth/color type/interlace)
  and missing files;
- PNG filters 0..4 round-trip (RGB8 and RGBA8);
- probe contract: offline modes stay `gpu_calls=0`, `--snapshot-out` outside `--live` exits 2 and
  writes no file, live refusal exits 3 and writes no file, 4x MSAA dry-run plan retains
  `expected_g2_mask=0x400`, gates/defaults unchanged, Makefile/offline-CI wiring present.
