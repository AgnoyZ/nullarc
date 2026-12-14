# Item #33: conservative Metal capability reporting

Base: `upstream34/vram-layout-fix` at `49f928267a90aa16c9b619db66517fc609b05305`.
This candidate is offline only. No plugin was installed, no live driver was
altered, and no 780M pipeline was created or read back in this change.

## What the plugin claimed before

| Metal selector | Previous answer | Problem |
|---|---|---|
| `supportsTextureSampleCount:` | `framebufferColorSampleCounts & sampledImageColorSampleCounts & framebufferDepthSampleCounts & sampledImageDepthSampleCounts` | A RADV mask outside `{1,2,4,8}` (16x, for example) could be reported YES even though `nvmtl_vk_image_create_ms_full()` and `nvmtl_vk_depth_create_full()` refuse every count but 2, 4 and 8. |
| `supports32BitFloatFiltering` | unhandled: the forwarding net returned NO | The answer did not come from RADV's linear-filter format feature at all. |
| `supports32BitMSAA` | unhandled: the forwarding net returned NO | Same; no format or sample-count contract existed. |
| `supportsVertexAmplificationCount:` | unhandled: the forwarding net returned NO | Correct conservative answer, but by accident: the encoder forwards `setVertexAmplificationCount:viewMappings:` as a no-op. |
| `supportsBCTextureCompression` | hardcoded `YES` | Did not consult `VkPhysicalDeviceFeatures.textureCompressionBC`. |

`supportsRaytracing` already follows `VK_KHR_acceleration_structure` +
`VK_KHR_ray_query` availability and is unchanged.

## RADV query paths and the new rules

All answers now come from `nvmtl_vk_capability_snapshot()` in
`src/nmplugin/nvmtl_vk.c`, evaluated by the pure contract in
`src/nmplugin/nvmtl_capability_contract.h`.

| Capability | RADV query path | Plugin carry constraint | Reported answer |
|---|---|---|---|
| `supportsTextureSampleCount:` | `VkPhysicalDeviceLimits.framebufferColorSampleCounts & sampledImageColorSampleCounts` (and the depth pair) | MSAA create carries only 2, 4 and 8; single-sample is always creatable | mask intersected with `1|2|4|8`; count 1 is YES on a live device, 16 is NO |
| `supports32BitFloatFiltering` | `vkGetPhysicalDeviceFormatProperties` on `R32_SFLOAT`, `R32G32_SFLOAT`, `R32G32B32A32_SFLOAT` requiring `SAMPLED_IMAGE_BIT` and `SAMPLED_IMAGE_FILTER_LINEAR_BIT` | `nvmtl_pixfmt()` maps all three formats | YES only when all three formats filter linearly |
| `supports32BitMSAA` | `vkGetPhysicalDeviceImageFormatProperties` on the nine 32-bit integer/float formats, 2D, optimal tiling, mutable format, `COLOR_ATTACHMENT|TRANSFER_SRC|TRANSFER_DST|SAMPLED`, requiring sample counts 2, 4 and 8 | the multisample create path requests exactly those usage flags and carries 2/4/8 | YES only when every named format supports the carried MSAA sizes |
| `supportsVertexAmplificationCount:` | `VkPhysicalDeviceVulkan11Features.multiview` | `setVertexAmplificationCount:viewMappings:` is not implemented: no view mapping is carried | count 1 YES (identity path); count 2 NO until the encoder carries view mappings; a pipeline descriptor asking for >1 is refused with a readable error |
| `supportsBCTextureCompression` | `VkPhysicalDeviceFeatures.textureCompressionBC` | `nvmtl_pixfmt()` maps the BC formats | the feature bit, no longer a constant |

The 32-bit MSAA probe deliberately mirrors `nvmtl_vk_image_create_ms_lifetime_body()`:
the plugin always asks for colour attachment, transfer source/destination and
sampled usage on a mutable-format image, so a query that omits those flags
would overstate what the plugin can allocate.

## Minimal pipeline/format contract

A capability is only exposed where a small test defines what YES means:

* **MSAA** — create a 4-sample texture, draw a fullscreen triangle, resolve, read back `255,0,0,255`.
* **32-bit float linear filtering** — upload `R32Float` texels `0.0, 1.0`, sample at the midpoint through a linear sampler, read back `0.5`.
* **32-bit MSAA** — allocate a 4-sample `R32Uint` texture and clear/resolve a 4-sample `RGBA32Float` texture to `0.25,0.5,0.75,1.0`, then read the resolved floats back.
* **Vertex amplification** — count 2 needs a pipeline with `maxVertexAmplificationCount = 2`, two view mappings and two slices. The encoder does not carry the mappings, so the selector answers NO and the live check stays blocked. `newRenderPipelineStateWithDescriptor:` reads `maxVertexAmplificationCount` before Vulkan init and refuses any count above 1 with the readable error `pipeline: REFUSED - maxVertexAmplificationCount N is not supported…` instead of silently building the single-view pipeline; count 1 stays accepted.
* **BC** — upload one constant-red BC1 block, sample it and read back `1,0,0`.
* **16x MSAA** — even if RADV reports a 16x bit, texture creation must not claim support.

## Vertex amplification boundary (traced 2026-12-09)

* `newRenderPipelineStateWithDescriptor:` (`NVMTLDevice.m`) previously never
  read `maxVertexAmplificationCount`: a descriptor asking for count 2 was
  silently accepted and built as an ordinary single-view VkPipeline. It now
  refuses such descriptors before Vulkan init with the amplification error.
* `setVertexAmplificationCount:viewMappings:` has no implementation in
  `NVMTLRenderCommandEncoder` (`NVMTLObjects.m`); the call falls through the
  forwarding net (`NVMTLForward.m`) as a zero-returned SPI-STUB no-op. Until
  the encoder carries the view mappings, the contract stays NO for count 2.
* The probe measures both sides independently of the selector:
  `vertex-amplification-count-1-identity` (a pipeline with
  `maxVertexAmplificationCount = 1` builds and draws slice 0 only, slice 1
  keeps its clear colour) and `vertex-amplification-count-2-pipeline-refused`
  (a count-2 descriptor fails pipeline creation with the readable
  amplification error).
* The count-1 readback needs two correct passes: a layered preclear with
  `renderTargetArrayLength = 2` so **both** slices start red, then a
  `MTLLoadActionLoad` draw so the pass does not clear slice 1 green before the
  draw lands in slice 0. The 2026-12-10 live run failed here (`both slices
  0,255,0,255`) because the preclear was non-layered and the draw used a
  clear load over a two-layer attachment view; that was a probe defect, not a
  plugin one. The offline checks in `tests/test_nmplugin_metal_capabilities.py`
  pin the preclear, the load action and the layered clear scope.
* 2026-12-14 translator audit (read-only): a vertex shader with
  `[[amplification_id]]` and `[[amplification_count]]` compiles, but the
  translated SPIR-V has no `ViewIndex` builtin and substitutes the constants 0
  and 1 for the two inputs. The translator therefore cannot carry two distinct
  amplified views yet. See `docs/ITEM70-RT-VA-AI-MATRIX.md` Part B.

## Offline artifacts

| Path | Purpose |
|---|---|
| `src/nmplugin/nvmtl_capability_contract.h` | Pure snapshot → answer contract; no Vulkan dependency |
| `src/nmplugin/nvmtl_vk.c` | `nvmtl_vk_capability_snapshot()` and the RADV format/image queries |
| `src/nmplugin/NVMTLDevice.m` | The five device selectors wired to the contract |
| `tests/fixtures/metal_capability_api_cases.tsv` | Synthetic RADV result → expected selector answer cases |
| `tests/fixtures/metal_capability_readback.json` | Readback contracts for the live probe; explicitly not executed |
| `tests/test_nmplugin_capability_contract.c` | CPU fixture runner under ASan/UBSan |
| `tests/test_nmplugin_metal_capabilities.py` | Compiles/runs the fixture, checks the query paths and validates the readback fixture |
| `tools/mtlprobe/capprobe.m` | `--api` report and `--live` readback probe (not run here) |

Run the offline checks with:

```sh
make test-nmplugin-metal-capabilities
python3 -B tests/test_nmplugin_metal_capabilities.py
```

The plugin itself was compiled in this candidate with the existing
`src/nmplugin/build.sh` flags but was not installed or loaded.

## Live readback checks that remain

These require an owner-approved 780M run and are **not** satisfied by this
offline candidate:

1. `tools/mtlprobe/capprobe.m --api` on the live stack, recording all selector answers.
2. 4x `RGBA8Unorm` clear + resolve readback `255,0,0,255`.
3. `R32Float` linear midpoint readback `0.5 ± 0.0005`.
4. 4x `RGBA32Float` clear + resolve readback `0.25,0.5,0.75,1.0`.
5. 4x `R32Uint` multisample allocation succeeds when `supports32BitMSAA` is YES.
6. BC1 constant-red sampling reads back `255,0,0,255` when BC is YES.
7. `supportsTextureSampleCount:16` answers NO on a 780M whose RADV mask advertises 16x.
8. A count-1 amplification pipeline (explicit `maxVertexAmplificationCount = 1`) builds and draws slice 0 only; slice 1 keeps its clear colour.
9. A count-2 amplification descriptor fails pipeline creation with the readable amplification refusal, independently of the selector.
10. Vertex amplification count 2 rendering remains blocked until `setVertexAmplificationCount:viewMappings:` is implemented; the two probes above cover the count-1 and refusal boundaries without it.

Until those run on hardware, the capability answers are an offline candidate
and must not be described as hardware-accepted.