# Original34 RADV submission experiment

This is a separately scoped, active source recipe for default branch
`upstream34/vram-layout-fix`. It does not make the historical `patches/`
directory an apply list. It contains no kernel, firmware or runtime binary.

`0003-radv-exact-completion-bookkeeping.patch`, the dependent
`0004-radv-exact-multitarget-wait-query.patch` and then
`0005-radv-exact-cs-dependency-guard.patch` and
`0006-radv-exact-cs-shape-guard.patch` are **separate R3 source-only
prerequisites**, not patches automatically applied by the runtime/tail
recipes below. The dedicated CPU runners test the pinned sync provider;
0004 follows 0003 and also changes its internal userspace backend header.
The new capability defaults false and no production initializer enables it.
0005 additionally changes the CS wrapper: exact mode waits for payload
completion on the CPU before a consumer submit and refuses unsupported
nonempty legacy dependency chunks. Legacy behavior remains unchanged. None
of the earlier patches gives a fragmented or mixed-engine CS an aggregate
exact fence. 0006 follows 0005 and accepts only one native-size homogeneous
GFX/compute batch (1–64 IBs, instance/ring zero) in proposed exact mode; all
other shapes refuse before dependency waits/submission/output attachment.
Its actual-source CPU runner reproduces the 0005-only boundary and tests
8 accepted/80 refused shapes plus legacy behavior. None
of these patches implements or enables an exact native backend, native GPU
queue dependencies or a deployment. See
[R3 design, CPU evidence and remaining admission work](../docs/BUILD34-EXACT-COMPLETION.md).

Patch 0007 adds the bounded receipt cache. The separate CPU pairing target
connects that cache to the staged build34 submit/wait/ACK handlers. Its
adapter requires a connection-bound owner and an independent prefix operation.
See [Mesa transport pairing](../docs/BUILD34-SUBMIT-RECEIPT.md#mesa-transport-pairing).

Patch 0009 fixes the Darwin BO table in `src/amd/common/darwin/ac_darwin_drm.c`
(the Cobalt64 base, unchanged by 0001-0008): `acd_bo_free()` cleared
`core->bos[handle]` only *after* the kernel `BO_FREE` ioctl, and PhxBringup reuses
the lowest free slot at once, so a concurrent `acd_bo_alloc()` on another thread
could receive the same handle inside that window and find the stale entry —
`radv-darwin: kext returned BO handle 308 twice`, `-EIO` reported by RADV as
`VK_ERROR_OUT_OF_DEVICE_MEMORY`, and a kernel BO leaked by the dup branch
(observed 2026-12-01 in `qlmanage` and `Preview` on the 780M). The patch clears
the entry under `bo_lock` (with the `N48N_MAX_BOS` bound) *before* the ioctl and
makes the dup branch release the kernel BO, as `acd_create_bo_from_user_mem()`
already did. It is userspace-only: `PhxBringup.cpp` is untouched. Reproduce and
verify offline, no Mesa checkout needed:

```sh
make test-build34-bo-handle-dup         # fixed order, ASan+UBSan, + patch parse check
make test-build34-bo-handle-dup-tsan    # fixed order, TSan
make test-build34-bo-handle-dup-before  # unpatched order: reproduces the dup and the leak
python3 -B tests/test_build34_bo_handle_dup_patch.py --mesa-source /path/to/mesa  # git apply --check, fwd and -R
```

Patch 0010 retires the legacy Navi48 ABI 1.10 `reserved[3..7]` per-session VRAM
budget clamp in `src/amd/common/darwin/ac_darwin_budget.h` and
`ac_darwin_drm.c`. NullArc Phoenix shares the same 192-byte info block
(`PhxNativeABI.h:364-376`) but sets `reserved[3] = PHXN_SURF_SHARE_VERSION /
PHXN_VCN_ABI` (1 when `debug.phx_surfshare` or `debug.phx_vcn_vt` is on) and
`reserved[4..7]` to per-context recovery telemetry (`0` on a healthy context).
The old decode read bit 0 of `reserved[3]` as `N48N_BUDGET_VALID` with cap and
avail from telemetry, clamping `vram.total_heap_size` and
`cpu_accessible_vram.total_heap_size` to **0** and shrinking a post-login
client's APU `DEVICE_LOCAL` heap from `4565.33 MiB` to `1365.33 MiB` (`-70%`)
while reporting telemetry as `AMDGPU_INFO_VRAM_USAGE`. Because `reserved[3]`
bit 0 is indistinguishable between the two ABIs, the legacy budget channel is
retired: `acd_budget_valid()` is always false, `acd_apply_budget()` is a no-op,
and `acd_info_memory()` reports the kernel's real `vram_vis_total +
vram_hi_total` and `vram_total - vram_free`. Patch 0009 and 0010 touch
disjoint regions of `ac_darwin_drm.c` and apply sequentially in either order.
It is userspace-only: no kernel ABI or `kKextBuild` change. Reproduce and
verify offline (a Mesa checkout is optional; the C harness runs under
ASan/UBSan in both modes):

```sh
python3 -B tests/test_item268_radv_vram_clamp_patch.py  # standalone patch + before/after C harness
python3 -B tests/test_item268_radv_vram_clamp_patch.py --mesa-source /path/to/mesa  # + 0009/0010 apply both ways
```

See [Item 268 provenance, dry-run build and staging recipe](../docs/ITEM268-RADV-VRAM-CLAMP-AND-DUP-HANDLE.md).

`0001-radv-original34-immutable-ib-tail.patch` modifies exactly three MIT Mesa
Darwin transport files. The input hashes and the 30-file build/test dependency
closure are pinned by `tools/upstream34_layout/radv_ib_tail_sources.json`.
See [the design, provenance and acceptance limits](../docs/BUILD34-RADV-IB-TAIL.md).

The explicit environment setting `RADV_DARWIN_BUILD34_IB_TAIL=1` enables the
compute-only experiment when a new Mesa shared core is created. It is disabled
by default and refused for WindowServer. Do not set it globally or use it to
start a desktop. This recipe does not install or load anything, initialize a
GPU or authorize a hardware scope. The original staging/probe recipe does not
supply a full RADV dylib; the separate compile-only runtime recipe below does.

To stage the patch from an independently verified matching Mesa source tree:

```sh
python3 tools/upstream34_layout/radv_ib_tail.py \
  --mesa-source /path/to/verified/mesa --out build/radv-tail-source-private
```

Add `--compile-probe` with a fresh output path to freeze the complete dependency
closure and compile/sign the x86_64 native probe. Compilation never executes
the resulting binary, including with `--check` or invalid arguments. The
native probe links the actual Mesa core, VA allocator, sync provider and CS
marshaller. It replaces only the platform open/map/call boundary to enforce
one direct PCI-verified client, without proxy fallback or open retries.

Run CPU verification separately:

```sh
python3 tools/test_build34_radv_ib_tail.py \
  --mesa-source /path/to/verified/mesa --out build/radv-tail-host-private
```

All CPU executions use fake platform ops. The native probe still requires a
fresh separately pinned, independently recoverable hardware scope for each
policy; neither recipe arms one. Build41/build42 are rejected, not candidates.

## Full runtime compilation and CPU load check

`tools/upstream34_layout/radv_ib_tail_runtime.py` accepts the **complete** Mesa
baseline after the same 19 reviewed patches, including archived symlinks. It
checks the full 12,969-file/link inventory against
`tools/upstream34_layout/radv_ib_tail_runtime_sources.json`, stages the existing
three-file patch and requires its output to match the hardware-tested sources.
It then applies `0002-radv-original34-tail-enumeration-owner.patch` to the
separately pinned MIT `radv_physical_device.c`. Only exact opt-in value `1`
retains a core owner across physical-device enumeration and subsequent device
creation. The physical device's existing destructor releases that owner.
Default/`0` enumeration remains unchanged. This fourth file has separate CPU
and runtime-build evidence; it is not covered by the earlier transport GPU test.
It never applies the historical kernel patches or builds a kernel.

Use native x86_64 macOS and Python 3.10 or later. Prepare an isolated Python
environment with Meson 1.9.1, Ninja 1.13.0, Mako 1.3.10, MarkupSafe 3.0.3,
PyYAML 6.0.3 and packaging 25.0. Provide glslang 16.5.0 and pkg-config in the
explicit tool directories. The manifest records glslang's immutable source
commit/archive hash; it is a build tool, not a runtime component. CMake 3.31.6
can compile it privately with external dependencies, SPIR-V optimization,
HLSL, precompiled headers, tests and installation disabled. No dependency is
installed automatically by this recipe.

```sh
nice -n 15 taskpolicy -b /path/to/venv/bin/python \
  tools/upstream34_layout/radv_ib_tail_runtime.py \
  --mesa-source /path/to/complete/verified/mesa \
  --out build/radv-tail-runtime-private \
  --toolchain-bin /path/to/venv/bin \
  --toolchain-bin /path/to/glslang/bin \
  --toolchain-bin /path/to/pkg-config/bin
```

Each attempt needs a fresh output. Meson uses `--wrap-mode=nofallback` and
Ninja compiles only the RADV dylib target with `-j1`. The recipe verifies
Mach-O x86_64/dylib identity, system-only runtime dependencies, required
exports, the actual compiled transport/header dependencies and their presence
in the dylib link closure, including the fourth enumeration source and its
Darwin DRM header. It signs the output and performs an export/service
policy load check with physical-device enumeration disabled.

The load check uses a separate IOKit interposer dylib. Before loading its
target, it tests the open blocker with a null service and requires the expected
blocked call; an unavailable guard stops before target loading. The counter is
then reset and must remain zero throughout target load, export/service checks
and unload. This checks linking and CPU-only loading, not Vulkan execution.

Test all seven blocked API entrypoints, a benign library and a missing export
using only CPU fixtures and null/invalid IOKit handles:

```sh
python3 tools/test_build34_radv_runtime_smoke.py \
  --out build/radv-tail-runtime-smoke-tests-private
```

Test the actual baseline/patched enumeration function, actual DRM wrapper
functions and real shared core/VA allocator with CPU platform fixtures:

```sh
python3 -B -I tools/test_build34_radv_enumeration_owner.py \
  --mesa-source /path/to/complete/verified/mesa \
  --transport-source /path/to/staged/source/src/amd/common/darwin \
  --out build/radv-tail-enumeration-owner-cpu-private
```

The runner verifies all 30 transport dependencies, the wrapper and fourth-file
hashes, the unchanged hardware-tested transport outputs, and the protected
original34 source. Its physical-device constructor is a CPU fixture with real
core acquisition/release, not full Vulkan execution. It explicitly records the
baseline's existing orphaned profile sync clone; this patch does not fix it.

After a successful complete build, exercise its actual Vulkan enumeration,
dedicated-compute logical-device creation and destruction with a separate CPU
IOKit fixture:

```sh
python3 -B -I tools/test_build34_radv_runtime_enumeration.py \
  --runtime build/radv-tail-runtime-private \
  --out build/radv-tail-runtime-enumeration-cpu-private
```

The fixture audits every runtime IOKit import, tests its dependent-dylib open
interposition before loading RADV, and implements only fake setup/teardown in
CPU memory. Its only real IOKit helper constructs a matching dictionary.
Native submit/wait selectors and all unexpected calls are rejected. This tests
the full Vulkan CPU lifecycle, not GPU execution or shader correctness.

Results, logs, the source snapshot and the dylib stay in ignored `build/`.
Successful compilation does not install the library, select it for an
application, enable the opt-in policy or authorize a GPU scope. The existing
bounded probe comparison is separate from any future full-runtime hardware
acceptance. No binary artifact is uploaded by these commands.

## Complete-runtime probe preparation

Prepare the separate native probe/guard from the verified four-file runtime:

```sh
nice -n 15 taskpolicy -b python3 -B -I \
  tools/upstream34_layout/radv_ib_tail_runtime_probe.py \
  --runtime build/radv-tail-runtime-private \
  --out build/radv-tail-complete-probe-private \
  --glslang /path/to/pinned/glslangValidator
```

This compiles/signs the probe and dependent guard, freezes the private runtime,
and executes only the no-client interposition/forwarding self-test. It never
invokes GPU mode. CPU-only fault tests require separate fresh outputs:

```sh
nice -n 15 taskpolicy -b python3 -B -I tools/test_build34_radv_runtime_probe.py \
  --runtime build/radv-tail-runtime-private \
  --out build/radv-tail-complete-probe-cpu-private \
  --glslang /path/to/pinned/glslangValidator
nice -n 15 taskpolicy -b python3 -B -I tools/test_build34_radv_runtime_guard.py \
  --cpu-probe build/radv-tail-complete-probe-cpu-private/compiled \
  --runtime build/radv-tail-runtime-private \
  --out build/radv-tail-complete-guard-cpu-private
```

The [scope and evidence limits](../docs/BUILD34-RADV-RUNTIME-PROBE.md) remain
mandatory. CPU binaries are explicitly identified and cannot admit a hardware
scope. Real execution needs a fresh independent recovery/deadline packet; no
launcher, installation or automatic GPU retry is part of these commands.

The subsequent [bounded complete-runtime hardware result](../docs/BUILD34-RADV-RUNTIME-PROBE.md#complete-runtime-hardware-result)
passed two whole-arena compute dispatches with actual changed bytes at the
same IB address, then independently recovered and retired. This verifies the
explicit opt-in compute workaround only; it does not enable the default policy,
install a runtime, fix the unchanged kernel's single-IB path or accept graphics,
desktop or FPS behavior.
