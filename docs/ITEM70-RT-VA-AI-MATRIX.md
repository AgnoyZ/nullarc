# Item #70 — Metal RT, vertex amplification and Wave32 AI matrix (Stages 1 + 1B)

Status: **Stage 1 offline + live-probe baseline complete; Stage 1B plugin fix
implemented and offline-verified only.** The Stage 1 live Metal RT probe
exercised the 780M and failed at the plugin descriptor boundary, raising
`debug.phx_hang_kills` from 0 to 1. All further live GPU work in this session
was aborted under the Wave32/fault-counter safety rule. Stage 1B changes only
`src/nmplugin/`, tests and docs; nothing was installed, replaced or loaded, and
no kext, EFI, AuxKC, NVRAM, WindowServer or live bundle was touched.

## Environment

| Item | Value |
|---|---|
| OS | macOS 26.7.2 (`25G332`), Darwin 25.6.0 x86_64 |
| GPU | AMD Radeon 780M, `gfx1103`, 4 GiB UMA |
| Live kext | `org.drip.PhxBringup` 1.0.0, UUID `D5FDA1EF-DB5E-325D-BD8F-1011F3675485`, build 36 / stage V2 |
| Live accel | `com.luuumi.PhxAccel` 0.3, UUID `96594E77-4593-3299-862E-FE6DF3455F6F` |
| Live Metal plugin | `/System/.../PhxGPU/NVMTLDriver.bundle` (via `/Library/GPUBundles/NVMTLDriver.bundle`) |
| Translator | `libnvmtl_translate.dylib`, SHA-256 `adee7bf5…3b92e50a2` (14.4 MiB) |
| WindowServer | PID 204 before, during and after every probe |
| Clean baseline | all five Phx counters 0 before the first GPU experiment |
| Dirty after | `debug.phx_hang_kills = 1`; the other four stayed 0 |

The live translator is the deployed one; the worktree's `src/nmplugin/` was
only compiled offline (`src/nmplugin/build.sh`, 334 pre-existing warnings) and
never installed.

## Part A — Metal ray tracing end to end

### Tool

`tools/rtprobe/mtl_rt_probe.m` (built by `tools/rtprobe/build.sh`, `make
mtl-rtprobe`) is the Metal counterpart of the Vulkan `rtprobe.c`. It uses the
same one-triangle scene, the same 64×64 ray grid and the same
`tools/rtprobe/rtprobe_analytic.h` reference:

1. creates the NVMTL device and checks `supportsRaytracing` /
   `supportsRaytracingFromRender`;
2. builds a one-triangle BLAS (`MTLPrimitiveAccelerationStructureDescriptor`)
   and a one-instance TLAS (`MTLInstanceAccelerationStructureDescriptor`) with
   `MTLAccelerationStructureCommandEncoder`;
3. compiles a Metal compute kernel using
   `metal::raytracing::intersector<triangle_data, instancing>` and
   `acceleration_structure<instancing>` (the ray-query equivalent);
4. dispatches with `RADV_PERFTEST=cswave32` + `NVMTL_COMPUTE_WAVE_SIZE=32`,
   reads back hit mask, barycentrics and `t`, and compares every pixel with the
   CPU reference.

The probe refuses to dispatch unless both Wave32 variables are set, refuses to
start on a dirty Phx counter, and fails if any counter increments or if the
WindowServer PID changes.

### Live result (first and only GPU experiment)

```sh
RADV_PERFTEST=cswave32 NVMTL_COMPUTE_WAVE_SIZE=32 \
  build/tests/mtl_rt_probe --size 64
```

```
phx health (before): hang_kills=0 soft_resets=0 uma_vram_faults=0 zc_faults=0 pm_errors=0
WindowServer pid: 204
device: AMD Phoenix captured profile (RADV PHOENIX) (class NVMTLDevice)
supportsRaytracing: YES
supportsRaytracingFromRender: YES
maxThreadsPerThreadgroup: 1024
BLAS: size 384, scratch 504, refit 504
TLAS: size 448, scratch 536, refit 536
compute pipeline: threadExecutionWidth 32
dispatch: 64x64 rays in 3027.289 ms
pixels: 4096  analytic hits: 512  gpu hits: 0
hit/miss mismatches: 512  barycentric bad: 0  t bad: 0
phx health (after, in-process): hang_kills=0 soft_resets=0 uma_vram_faults=0 zc_faults=0 pm_errors=0
WindowServer pid after: 204
RESULT: FAIL
```

A later process start saw `debug.phx_hang_kills = 1`. The 3.0 s dispatch for a
4096-ray triangle, followed by the watchdog kill after the process had already
printed its post-check, is a hung traversal, not a slow dispatch. The display
stayed up (WindowServer 204 unchanged), and no other counter moved.

### Root cause (plugin side, not the translator)

The translator emits valid `SPV_KHR_ray_query`. The cached SPIR-V for the probe
kernel (`~/Library/Caches/nvmtl/spvcache/<sha>.kernel…spv`) contains:

```
%38 = OpTypeAccelerationStructureKHR
%_ptr_UniformConstant_38 = OpTypePointer UniformConstant %38
%40 = OpVariable %_ptr_UniformConstant_38 UniformConstant
...
OpDecorate %40 DescriptorSet 0
OpDecorate %40 Binding 1
...
%68 = OpLoad %38 %40
OpRayQueryInitializeKHR %62 %68 %96 …
```

The plugin side cannot satisfy that binding:

* `src/nmplugin/nvmtl_vk.c:2688` `binding_type()` returns only storage buffer,
  uniform buffer, sampled image, sampler and storage image. There is **no**
  `VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR` anywhere in `nvmtl_vk.c`.
* The fixed set layout (`g_setLayout`, `nvmtl_vk.c:2739`) therefore declares
  binding 1 as `VK_DESCRIPTOR_TYPE_STORAGE_BUFFER`, while the shader reads it as
  a `UniformConstant` acceleration structure.
* `src/nmplugin/NVMTLObjects.m:4549`
  `setAccelerationStructure:atBufferIndex:` only calls
  `setBuffer:offset:atIndex:`, i.e. binds the AS backing `VkBuffer`, not the
  `VkAccelerationStructureKHR` handle.

A storage-buffer descriptor read as an acceleration-structure handle is an
invalid traversal input: the shader sees no hits, and the invalid handle is the
most plausible cause of the watchdog kill.

### Verdict

`supportsRaytracing` is honest about Vulkan availability, and BLAS/TLAS builds
work, but **Metal ray-query dispatch is not usable on this stack**. The failure
is in the open `src/nmplugin/` descriptor model, not in the closed
`libnvmtl_translate.dylib`. It is not a one-line fix: the global binding table
and set layout must gain a per-pipeline acceleration-structure descriptor
(mutable descriptor or a per-pipeline layout) plus an AS slot kind and an AS
descriptor write, and the change must be live-verified. That verification is
forbidden in this session by the now-dirty hang counter, so no speculative
change was landed.

Minimal reproducer: `tools/rtprobe/mtl_rt_probe.m`. The Vulkan-side
`tools/rtprobe/rtprobe.c` still passes and is unaffected.

### Stage 1B — plugin acceleration-structure descriptor fix (offline only)

The cached probe SPIR-V was decoded to pin the exact binding contract before
changing `src/nmplugin/`:

```
binding 0  %40  StorageBuffer   (output)
binding 1  %51  UniformConstant %38 = OpTypeAccelerationStructureKHR
binding 2  %45  StorageBuffer   (width)
binding 31 %62  StorageBuffer NonWritable (_uid user_instance_id side table)
```

Binding 1 is the acceleration structure read by `OpRayQueryInitializeKHR`;
binding 31 is a plugin-internal `_uid` side table and remains bound by the
encoder. A second ray-query kernel cache entry shows the same layout
(binding 0 output, binding 1 AS, binding 31 `_uid`).

#### Path 1 selected: mutable AS descriptor band

A CPU-only RADV capability probe (`vkCreateInstance` / `vkCreateDevice` +
`vkGetDescriptorSetLayoutSupport`, zero queues, zero command buffers, zero
submissions) was run against the live `/Library/GPUBundles/nvmtl/libvulkan_radeon.dylib`.
RADV reports `accelerationStructure`, `rayQuery`, `mutableDescriptorType` and
`bufferDeviceAddress` enabled, and every queried mutable-AS layout is
`VK_TRUE`:

| Case | Layout | Supported |
|---|---|---|
| 1 | single `MUTABLE_EXT{STORAGE_BUFFER, ACCELERATION_STRUCTURE_KHR}` | `VK_TRUE` |
| 2 | plain `ACCELERATION_STRUCTURE_KHR` | `VK_TRUE` |
| 3 | 32 × `MUTABLE_EXT{STORAGE_BUFFER, AS}` + 1 storage buffer | `VK_TRUE` |
| 4 | 32 × `MUTABLE_EXT{STORAGE_BUFFER}` + 1 storage buffer | `VK_TRUE` |
| 5 | single `MUTABLE_EXT{AS, STORAGE_BUFFER}` (reversed list) | `VK_TRUE` |

Path 2 (a separate per-pipeline RT layout parsed from SPIR-V) was therefore not
needed. Phx counters stayed `1 0 0 0 0` and WindowServer stayed PID 204 around
the probe.

#### Implementation

* **`src/nmplugin/nvmtl_rt_desc.h`** (new, pure C): slot kinds
  (`NONE/BUF/TEX/SAMP/TEXBUF/AS`), `nvmtl_slot`, the shared slot-bind helper
  with bounds checks, AS-vs-buffer mutual exclusion per slot (binding a buffer
  clears an AS slot and vice versa; any non-buffer transition bumps `texgen`),
  dirty-set and per-binding change-mask stamping, the fail-closed helpers
  `nvmtl_rt_as_descriptor_allowed` (`NVMTL_MUT_NOAS=1` escape hatch) and
  `nvmtl_rt_supports_raytracing` (conjunction of RT availability and AS
  descriptor readiness), and the descriptor-write planner
  `nvmtl_rt_build_buffer_write`. A disabled/empty/nil AS slot is always
  written as the legal fallback `STORAGE_BUFFER` dummy, never as a NULL AS.
* **`src/nmplugin/nvmtl_vk.c`**:
  * `g_rt_desc` is enabled only when `g_rt`, `g_mutable` (mutable descriptor
    feature), `NVMTL_MUT_NOAS` is not set, and the CPU-only
    `vkGetDescriptorSetLayoutSupport` query accepts the mutable-AS binding.
  * `g_mutable_buf` is enabled when `g_mutable_layout && g_rt_desc`; in that
    mode buffer-band bindings `0..NVMTL_NBUF-1` in `g_setLayout` become
    `VK_DESCRIPTOR_TYPE_MUTABLE_EXT` with
    `{STORAGE_BUFFER, ACCELERATION_STRUCTURE_KHR}`. The binding order is
    unchanged (RADV sorts bindings before indexing the parallel type lists).
  * `nvmtl_desc_pool_open()` mirrors the mutable buffer band with a sixth pool
    size (`STORAGE_BUFFER, sets`) for the `_uid`/non-mutable storage-buffer
    traffic, so the mutable band does not inflate the pool footprint.
  * `nvmtl_vk_bind_as(c, set, index, as)` is static (no new exports); it
    refuses when `g_rt_desc` is off, clears on NULL AS and binds an
    `NVMTL_SLOT_AS` otherwise.
  * `nvmtl_snapshot_set_md()` emits `VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR`
    writes with `VkWriteDescriptorSetAccelerationStructureKHR` chained through
    `pNext` for AS slots and plain `STORAGE_BUFFER` writes for buffer/dummy
    slots, preserving the dirty-only descriptor-copy mask.
  * `nvmtl_vk_supports_raytracing()` returns
    `nvmtl_rt_supports_raytracing(nvmtl_vk_rt_available(), nvmtl_vk_rt_descriptor_ready())`.
* **`src/nmplugin/nvmtl_vk.h`**: static prototypes for
  `nvmtl_vk_rt_descriptor_ready`, `nvmtl_vk_supports_raytracing` and
  `nvmtl_vk_bind_as` (keeps the export table at exactly 1103 symbols).
* **`src/nmplugin/NVMTLDevice.m`**: `supportsRaytracing` and
  `supportsRaytracingFromRender` now call `nvmtl_vk_supports_raytracing()`, so
  either an unavailable RT path or a refused mutable-AS descriptor layout
  fails closed to NO.
* **`src/nmplugin/NVMTLObjects.m`**: compute, render (vertex and fragment) and
  argument-encoder `setAccelerationStructure:` paths now bind the real
  `VkAccelerationStructureKHR` through `nvmtl_vk_bind_as`, retain the
  `NVMTLAccelerationStructure` in the command-buffer resource list, and keep
  the `_uid` side table bound at slot 31. The argument encoder writes the AS
  device address (matching `gpuResourceID`) into `[[id(n)]]` fields rather
  than the backing buffer address.

Offline unit coverage: `tests/test_nmplugin_rt_descriptors.c` (`make
test-nmplugin-rt-descriptors`, 115 checks, ASan+UBSan) exercises slot mutual
exclusion, dirty/change masks, bounds/set/kind clamping, descriptor-write
construction (`VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR` +
`VkWriteDescriptorSetAccelerationStructureKHR` pNext, cleared fallback data),
the fail-closed `supportsRaytracing` conjunction and the `NVMTL_MUT_NOAS` gate.

## Part B — Vertex amplification `count=2`

### Translator evidence (read-only)

A vertex shader with `[[amplification_id]]` and `[[amplification_count]]`
compiles through the live translator, but the translated SPIR-V **drops the
builtins and substitutes constants**:

```
%ushort_0 = OpConstant %ushort 0
%ushort_1 = OpConstant %ushort 1
...
OpConvertUToF %float %ushort_0      ; amplification_id  -> 0
OpConvertUToF %float %ushort_1      ; amplification_count -> 1
```

The entry point declares only `%gl_VertexIndex` and `%gl_Position`; there is no
`BuiltIn ViewIndex`, and the SPIR-V does not use `SPV_KHR_multiview` for it.
The AIR still carries `air.amplification_id` / `air.amplification_count`, so the
information is present at the AIR boundary and discarded by the translator's
lowering. This reconfirms the boundary recorded in
`src/nmplugin/nvmtl_vertex_amplification.h`: enabling multiview would draw both
views with identical geometry.

### Plugin evidence

* `src/nmplugin/NVMTLDevice.m:1860` refuses any
  `maxVertexAmplificationCount > 1` pipeline with a readable error.
* `setVertexAmplificationCount:viewMappings:` has no implementation; it falls
  through the forwarding net as a no-op (`nvmtl_vk.c:1466` notes it is
  "forwarded, not implemented").
* `nvmtl_vk.c:1468` keeps `vertex_amplification_carried = 0`, so
  `supportsVertexAmplificationCount:2` stays NO. The live device confirmed
  `supportsVertexAmplificationCount2=0`.

### Conclusion

`count=2` is blocked in the closed translator, not in `src/nmplugin/`. There is
no clean open-side staging that keeps the selector NO: carrying view mappings
without a `ViewIndex` lowering would produce two identical views. Keep the
current conservative answer; do not wire the encoder until the translator emits
`ViewIndex` (or `SPV_KHR_multiview` view masks) for `[[amplification_id]]`.

## Part C — Wave32 local AI matrix

### Runtime inventory (read-only, this host)

`ollama`, `llama-cli`, `llama-bench`, `mlx_lm.generate` are absent; the Python
environment has no `mlx`, `coremltools`, `torch` or `numpy`. The only local
inference evidence is the earlier item #51 acceptance report
(`~/phx-live-evidence/item51-local-ai/LIVE-780M-LOCAL-AI-ACCEPTANCE.md`) and
the RADV Vulkan wrapper `tools/ai/nullarc-ai.sh`. No package was installed and
no model was downloaded.

### Wave32 audit

* `tools/ai/phx_vk_audit.c` still compiles offline (glslang + Vulkan headers +
  the live loader) and exits 0 only on a 32-lane split. **Its live run was not
  repeated in this session**: `debug.phx_hang_kills` was 1 after the RT probe,
  and the safety rule forbids another GPU test from a dirty baseline. The
  previously recorded live acceptance (2026-12-14) is Wave32 (max lane 31,
  `gl_NumSubgroups = 2`).
* New `tools/ai/phx_mtl_audit.m` (`make phx-mtl-audit`) is the Metal-side,
  bounded companion:
  * `--api` (no pipeline, no GPU work) was run live:
    `supportsRaytracing=1`, `supportsVertexAmplificationCount2=0`,
    `maxThreadsPerThreadgroup=1024`, counters unchanged at `1 0 0 0 0`.
  * `--wave` dispatches one 64-lane workgroup and reads
    `[[thread_index_in_simdgroup]]`; the translator lowers it to SPIR-V
    `SubgroupLocalInvocationId` (verified in the cached SPIR-V), so a maximum
    lane of 31 proves Wave32 and 63 proves Wave64. Do **not** trust
    `threads_per_simdgroup`: the translator hardcodes it to `uint_32` and
    computes `simdgroup_index = local_index >> 5`.
  * `--mps` runs a 16×16 float `MPSMatrixMultiplication` and compares it with
    the CPU.
  * Both modes refuse to start unless `RADV_PERFTEST` contains `cswave32`,
    `NVMTL_COMPUTE_WAVE_SIZE=32` and all five counters are zero. They were
    implemented and built but **not executed live** in this session because the
    baseline is dirty.

### Verified-safe and blocked paths on the 780M (v0.4.0 strict AMFI)

| Path | State | Condition |
|---|---|---|
| RADV Vulkan compute / llama.cpp | verified safe (item #51; Wave32) | `RADV_PERFTEST=cswave32`, `NVMTL_COMPUTE_WAVE_SIZE=32`, clean counters |
| Generic Metal compute kernels | safe when wave-pinned | both Wave32 variables; clean counters |
| `MPSMatrixMultiplication` (16×16 probe) | implemented, live run pending clean baseline | Wave32 interlock; bounded size |
| `MPSNeuralNetwork` / Espresso (depthwiseConv_3x3 etc.) | blocked by default | only with `NVMTL_ALLOW_NN=<exact process>` **and** `NVMTL_COMPUTE_WAVE_SIZE=32`; kernels remain translation-dependent and unverified |
| CoreML / MPSGraph GPU path | unverified | CoreML may run out-of-process; the plugin's NN gate is keyed on the process name |
| Metal ray query | **fixed offline in Stage 1B; live verification pending clean baseline** | plugin now binds mutable AS descriptors; run `mtl_rt_probe` only post-reboot with clean counters and Wave32 interlock |
| `[[amplification_id]]` / count 2 | blocked | translator substitutes constants; no `ViewIndex` |

`NVMTL_ALLOW_NN` candidates: only short-lived, bounded, exact-named helper
processes whose Metal work is a single known MPS/NeuralNetwork kernel, with both
Wave32 variables in the environment. The live `nvrm610.conf` currently names
`Preview,qlmanage,QuickLookUIService`; do not enable `1`, `all`, `*`, or an
interactive/always-on process.

## Offline checks (all green)

```sh
make test-mtl-rtprobe-assets          # test_mtl_rtprobe_assets: OK
make test-rtprobe-analytic            # test_rtprobe_analytic: OK
make test-rtprobe-assets              # test_rtprobe_assets: OK
make test-nmplugin-vertex-amplification  # OK
make test-nmplugin-metal-capabilities    # 87/87 checks passed
make test-nmplugin-rt-descriptors        # 115 checks passed (ASan+UBSan)
make test-nmplugin-desc-array            # 2423 checks passed
make test-nmplugin-video-decode          # OK
make test-nmplugin-packed-yuv422         # 29 ok, 0 failed
make test-nmplugin-cache-integrity       # 1722 checks passed
make test-nmplugin-app-profile-wiring    # 6 tests OK
make test-ai                          # 23 tests OK
make test-phx-mtl-audit-assets        # test_phx_mtl_audit_assets: OK
make mtl-rtprobe                      # compiles tools/rtprobe/mtl_rt_probe.m
make phx-mtl-audit                    # compiles tools/ai/phx_mtl_audit.m
OUT=/tmp/item70-offline-build sh src/nmplugin/build.sh  # bundle builds offline,
                                      # 334 warnings (= baseline), 1103 exports (= baseline)
```

Known pre-existing offline quirks, unrelated to Stage 1B: `make
test-nmplugin-app-profile` has no rule (the binary target is
`build/tests/test_nmplugin_app_profile`, which passes), and
`tests/test_nmplugin_descriptor_mask.py` fails on a hardcoded `nvmtl_vk.c`
slice SHA-256 that already did not match at `d89d9d0`.

## Stage 2 — post-reboot live verification (owner-gated, not run)

1. Reboot to reset the five Phx counters to 0, verify
   `sysctl debug.phx_hang_kills debug.phx_soft_resets debug.phx_uma_vram_faults
   debug.phx_fb_zc_faults debug.phx_pm_errors` all read 0, and confirm
   WindowServer PID. If any probe trips a counter, change one variable per
   trial and stop.
2. Stage the Stage 1B `NVMTLDriver.bundle` for the live Metal path (owner
   install only; keep a rollback copy) and rebuild `tools/rtprobe/mtl_rt_probe`.
3. Under the Wave32 interlock (`RADV_PERFTEST` containing `cswave32`,
   `NVMTL_COMPUTE_WAVE_SIZE=32`), run
   `build/tests/mtl_rt_probe --size 64`. Acceptance: `supportsRaytracing: YES`,
   the RADV log line shows the mutable AS descriptor band active,
   `gpu hits: 512`, zero hit/miss mismatches, zero counter increments, and
   WindowServer PID unchanged. If RADV refuses the mutable AS layout,
   `g_rt_desc` stays 0 and `supportsRaytracing` must print `NO` (fail-closed),
   not dispatch.
4. Also verify `NVMTL_MUT_NOAS=1` forces `supportsRaytracing: NO`.
5. Re-run the live `phx_vk_audit` and `phx_mtl_audit --wave --mps` only with
   all counters at 0 and the same Wave32 interlock.
6. Keep `supportsVertexAmplificationCount:2` = NO until the translator lowers
   `[[amplification_id]]` to `ViewIndex`.