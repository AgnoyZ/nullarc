# Item 282: synthetic error command buffer NULL-CB guard

## Evidence (Item 278 crash, confirmed by the Item 280 source audit)

After a GPU fence stall disabled the NVMTL backend, the compositor recovery path returns a
synthetic error-returning `NVMTLCommandBuffer` for WindowServer instead of `nil`
(`-[NVMTLCommandQueue commandBuffer]`, `src/nmplugin/NVMTLObjects.m`). That object has no
Vulkan recording because `nvmtl_vk_cmd_begin()` failed; `nvk_cmdbuf.cb` is `NULL`.

The render encoder setup in `-[NVMTLCommandBuffer renderCommandEncoderWithDescriptor:]`
unconditionally called `nvmtl_vk_cmd_set_blend_color(&_c, defaultBlend)`. The setter passed
`c->cb` straight to `pvkCmdSetBlendConstants`, so RADV `radv_CmdSetBlendConstants` received a
NULL `VkCommandBuffer` and crashed WindowServer on the first post-disable frame.

## Fail-closed fix

- `src/nmplugin/nvmtl_cmd_cb_guard.h` defines the shared pure-C invariant:
  `nvmtl_cmd_cb_valid()`, `nvmtl_cmd_cb_ready()` and `NVMTL_CMD_CB_READY(c)`. A recording is
  ready only when the context pointer and its RADV command buffer (`c->cb`) are non-NULL.
- `nvmtl_vk.c` applies `NVMTL_CMD_CB_READY(c)` to the recording API class before any `pvkCmd*`
  call: render/pass state and pass begin (`set_blend_color`, `set_line_width`,
  `set_depth_bias`, stencil/depth/cull/viewport/scissor state, `begin_pass`, `empty_pass`,
  `clear_image`, attachment views, draws), compute (`dispatch*`), blit/transfer
  (`barrier*`, `fill_buffer`, `write_word`, `copy_*`, mipmaps), binding helpers and occlusion /
  acceleration-structure recording helpers. Invalid/synthetic command buffers return each
  API's existing failure value without mutating state or touching RADV. Healthy command
  buffers behave unchanged.
- `nvmtl_vk_cmd_begin()` now zeroes the caller's `nvk_cmdbuf` before the backend-down refusal,
  so the synthetic error CB always has `cb == NULL` even for an uninitialised/stack context.
- `-[NVMTLCommandBuffer renderCommandEncoderWithDescriptor:]` refuses early when
  `NVMTL_CMD_CB_READY(&_c)` is false: it returns an inert encoder (`_refused = YES`) with no
  RADV setup and no render-pass build. The queue's synthetic branch still records
  `NVMTL_CB_FAULT_LOST` and returns the error CB, so commit still completes with
  `MTLCommandBufferStatusError` / `DeviceRemoved`; the first failure is not overwritten.

## Offline validation (no GPU, no live driver, no system state)

- `tests/test_item282_nullcb_guard.c` (ASan/UBSan): exercises the guard predicate, the
  synthetic error CB shape, proves a guarded setter is never invoked with NULL, preserves
  healthy invocation, and pins the first-fault error propagation.
- `tests/test_item282_nullcb_guard.py`: source contract for the queue/early-refusal/guard
  wiring and hash-pin/frozen invariants, plus a compiled harness that cuts the real
  production recording functions from `nvmtl_vk.c` and runs them with fake RADV entry points.
  It asserts `null_radv_calls=0` for synthetic/NULL contexts and that healthy recording still
  forwards the expected arguments.
- Make target: `make test-item282-nullcb-guard` (also wired into `check-wave18c`).

No GPU probe, hardware acceptance, deployment, EFI/NVRAM/sysctl or live driver change is
performed or claimed by this offline fix.
