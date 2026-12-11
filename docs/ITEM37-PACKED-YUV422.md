# Item #37: packed YCbCr 4:2:2 (GBGR422/BGRG422)

Base: `upstream34/vram-layout-fix` at `49f928267a90aa16c9b619db66517fc609b05305`.
This candidate is offline only. No camera/app was run, no plugin was installed,
no Vulkan or Metal device was created, and no GPU work was submitted.

## What the audit found

| Layer | Finding |
|---|---|
| Metal formats | `MTLPixelFormatGBGR422 = 240` (YUY2: bytes `Y0 Cb Y1 Cr`) and `MTLPixelFormatBGRG422 = 241` (UYVY: bytes `Cb Y0 Cr Y1`). Both are 16 bpp, 2D non-mipmap, width must be even, clamp-to-edge only, and both sample as `(Cr, Y, Cb, 1)`. Source: `<Metal/MTLPixelFormat.h>` in the macOS SDK. |
| Vulkan formats | `VK_FORMAT_G8B8G8R8_422_UNORM = 1000156000` (bytes `G B G R`) and `VK_FORMAT_B8G8R8G8_422_UNORM = 1000156001` (bytes `B G R G`). Read as RGBA, G is Y, B is Cb and R is Cr, so each gives the same `(Cr, Y, Cb, 1)` sample as its Metal counterpart. The mapping is one to one. Source: `vulkan_core.h`. |
| Plugin mapping | There is none. `nvmtl_pixfmt()` in `src/nmplugin/NVMTLDevice.m` has no case for 240/241 and falls through to `return -1`; `newTextureWithDescriptor:` and `newTextureWithDescriptor:iosurface:plane:` then return nil. `copyIOSurfaceSharedTextureProperties:` refuses the ids earlier with the `f >= 130 && f < 250` guard. |
| IOSurface offsets | A packed 4:2:2 surface is single-plane. A CPU-only `CVPixelBufferCreate` of `'yuvs'`/`'2vuy'` on macOS 26 gives `bytesPerRow = width * 2` (padded, e.g. 1280 -> 2560) and `kIOSurfaceBytesPerElement = 4`, the two-pixel element. Bytes per pixel (2) and bytes per element (4) are different numbers; row arithmetic must use 2. |
| Existing fixtures | None covered packed 4:2:2. `tests/test_nmplugin_surface_key.py` models surface IDs, planes and seeds, and the VCN tests cover planar NV12/P010; neither exercises a packed chroma pair. |

## Live evidence and the decision

`docs/BUILD34-PRESENT-COPY.md` (measured 2026-11-27 on the 780M) records
`linear=0x00000000` / `optimal=0x00000000` from RADV for both
`VK_FORMAT_G8B8G8R8_422_UNORM` and `VK_FORMAT_B8G8R8G8_422_UNORM`,
while `VK_FORMAT_G8_B8R8_2PLANE_420_UNORM` is supported at `0x00c6d001`. With
no sampled-image feature on either tiling, the plugin's linear alias path would
fail at its `SAMPLED_IMAGE` check and a private image would fail
`vkCreateImage`, so a direct mapping would turn today's clean refusal into a
failed allocation on every camera frame. A software/compute unpack path is the
only way to carry these formats on the live stack and is a separate change with
no confirmed workload.

The criterion for touching the driver was therefore not met: the fixtures show
that the current refusal is the correct, consistent answer for a stack that
reports no 4:2:2 image features. The older imported profile dump under
`hardware/dumps/firebat_u6c/vulkan_profile_780m.json` lists the formats with
features, but it is not the live Darwin RADV measurement; it is kept only as a
data point and must be re-measured before any mapping is proposed.

## Fixtures added

| Path | Purpose |
|---|---|
| `src/nmplugin/nvmtl_packed_yuv422.h` | Pure contract: format ids and byte lanes, encode/decode and the `(Cr, Y, Cb, 1)` sample, row/pair/pixel offsets, dirty-rect pair widening, allocation bounds, and the feature gate for a direct VkImage. |
| `tests/test_nmplugin_packed_yuv422.c` | CPU-only fixtures under ASan/UBSan: 75% BT.601 colour bars in both byte orders, explicit chroma-order vectors, an exhaustive pair round trip, eight consecutive frames at per-frame plane offsets, and padded IOSurface update/plane arithmetic. |
| `tests/fixtures/packed_yuv422_support.tsv` | Synthetic `VkFormatFeatureFlags` -> whether a direct image is usable. The live all-zero row must answer no; the supporting branch and each missing bit are covered. |
| `tests/test_nmplugin_packed_yuv422.py` | Runs the fixtures and audits the production sources: `nvmtl_pixfmt()` refuses 240/241 today (compiled from the real function and SDK enum), the 130..249 IOSurface guard stays ahead of the surface dictionary, and the plane row/element queries the offset fixture models remain in place. |

Run the checks with:

```sh
make test-nmplugin-packed-yuv422
./build/tests/test_nmplugin_packed_yuv422
```

## Live acceptance cases that remain

None of these can be claimed from the offline fixtures. They need an
owner-approved 780M run and a real 4:2:2 producer:

1. Re-measure `vkGetPhysicalDeviceFormatProperties` for both packed formats on the live stack and record the exact feature masks.
2. If the masks are non-zero, add the mapping behind the contract's feature gate, then verify a camera/VideoToolbox `'yuvs'` and `'2vuy'` frame samples back to the expected colour bars.
3. Verify a dirty-rectangle upload that starts on an odd pixel widens to whole chroma pairs and does not shift colour.
4. Verify a sequence of at least 8 consecutive frames with a moving marker shows no stale or swapped chroma.
5. Verify a packed IOSurface with a padded `bytesPerRow` and a non-zero plane base uploads without reading past the plane.
6. Decide whether a software/compute unpack path is warranted; the live RADV feature masks above are the input to that decision.