# Item 331 — Native 3D metal-runtime core: Device / Queue / CommandBuffer lifecycle, ordering and error propagation (stage 3D)

- **Status:** CPU-only, offline, independent source + tests + audit + documentation for the stage 3D
  runtime core. No GPU/Metal/IOKit/Vulkan/RADV/LLVM execution, no live-state read/write, no
  deployment/install/reboot, no full-driver or hardware acceptance claim.
- **Base:** `origin/main` = `b8d39de` (merge of PR #282, Item 326 strict AIR vertex-buffer triangle).
- **Scope:** the independent native 3D runtime core in `src/native/runtime/` owns runtime objects
  (Device, Queue, CommandBuffer) and queue submission order:
  - Device / Queue / CommandBuffer state transitions, sticky error capture and terminal error
    propagation;
  - repeated submit / commit rejection, concurrent commits and concurrent object destruction;
  - per-queue nonzero queue id + strictly ascending queue-local `uint64_t` sequence, strict FIFO
    completion order, bounded in-flight backpressure, sequential device-lost drain;
  - generation-tagged nonzero `uint64_t` opaque handles for runtime objects, resources and immutable
    plans (same encoding as existing `nvmtl_native_bo_info.handle`:
    `(generation << 32) | (slot_index + 1)`);
  - typed C ABI callbacks to the adjacent layers: injected submit provider, 3E resource layer,
    3F immutable plan layer and 3G completion/notification layer;
  - real compilable adapters for the Metal frontend (`nvmtl_n3d_metal_adapter.{h,c}`) and the 2N
    standalone build (`nvmtl_n3d_standalone_adapter.{h,c}`).
- **Not changed:** no existing production file, `Makefile`, CI registration, other task directory,
  default path, gate, fallback mask, `kKextBuild=36`, Wave32 interlock or kernel/kext file is touched.
  Only new files under `src/native/runtime/` and `item331`-prefixed tests/script/doc are added.

## 1. Existing implementation and stage 3A–3C contract review

The design reuses, rather than duplicates, the existing pure-C production seams:

| Existing contract | Reused as |
|---|---|
| `src/nmplugin/nvmtl_native_device.h` (`nvmtl_native_status`, `nvmtl_native_queue_kind`, BO/transport conventions) | compatible status values (compile-time static assertions), queue kind enum and generation-tagged handle encoding |
| `src/nmplugin/nvmtl_native_cmdsched.h` (`nvmtl_native_cmdsched_submit`, `poll_completions`, `nvmtl_native_submit_desc/cb`) | concrete 2N standalone submit provider behind the injected submit callback |
| stage 3A `nvmtl_g2_pipeline_shape.h` / `nvmtl_g2_backend_ops.h` (ABI-v1 checked status domain) | Metal adapter status mapping and a linked production stage 3A module in the audit |
| stage 3B `nvmtl_g2_runtime_adapter.h` | not duplicated: the runtime core does not build pipeline shapes or clone G2 validation |
| stage 3C strict AIR capture headers (`nvmtl_air_compute_capture.h`, `nvmtl_air_render_capture.h`) | Metal adapter production status conversion and validated-capture record/fail entry |
| existing strict Metal frontend commit path (`NVMTLCommandBuffer` strict render/compute capture; refusal message `GPU submission disabled in strict mode`) | the Metal adapter offers the C ABI handoff point that a future strict frontend commit can call; the frontend itself is unchanged here |

This module deliberately does **not** create a resource table (3E owns resources), a planner (3F owns
immutable plans) or a synchronisation/fence engine (3G owns completion and notification). It stores
only runtime control objects and per-command-buffer retained handles that are passed to typed 3E/3F
callbacks and released in pairs.

## 2. Unified C ABI (`src/native/runtime/nvmtl_n3d_runtime.h`)

- **Handles:** `nvmtl_n3d_device_handle_t`, `nvmtl_n3d_queue_handle_t`, `nvmtl_n3d_cmdbuf_handle_t`,
  `nvmtl_n3d_resource_handle_t`, `nvmtl_n3d_plan_handle_t` are nonzero generation-tagged `uint64_t`
  values. `nvmtl_n3d_handle_is_valid()`, `nvmtl_n3d_resource_handle_make()` and
  `nvmtl_n3d_resource_handle_is_valid()` expose the encoding. Stale/destroyed/foreign handles fail
  closed with `NVMTL_N3D_ERR_STALE`; zero/malformed arguments return `NVMTL_N3D_ERR_INVALID`.
- **Submission identity:** `nvmtl_n3d_submission_id_t { queue_id, seq }`. `queue_id` is nonzero and
  equals the live queue handle; `seq` starts at 1 and strictly increases per queue. Sequence 0 in a
  terminal error notification means no queue sequence was allocated (encoding error, lost device or
  rejected submit provider).
- **Statuses:** `nvmtl_n3d_status_t` shares numeric values with `nvmtl_native_status` for OK, INVALID,
  NOMEM, BUSY, STALE, DEVICE_LOST, TRANSPORT, UNSUPPORTED, OVERFLOW and TIMEOUT, and adds
  `NVMTL_N3D_ERR_STATE = -37` for invalid state transitions/repeated commits/completion-order errors.
- **Typed adjacent callbacks** (each table carries `abi_version == 1`, exact `struct_size`, non-NULL
  callbacks as applicable, zero `reserved[4]`; an all-zero optional table disables that layer):
  - injected submit provider: `nvmtl_n3d_submit_ops_t { ctx, submit(ctx, request) }` (required);
    `nvmtl_n3d_submit_request_t` carries `queue_id`, `seq`, `queue_kind`, `cmdbuf`, the recorded
    `nvmtl_n3d_submit_entry_t` array (`plan`, `payload`, `resources`, `resource_count`) and a
    completion bridge `completion_cb(completion_ctx, queue_id, seq, status)` equivalent to
    `nvmtl_n3d_queue_complete(queue_id, seq, status)`;
  - 3F immutable plan layer: `nvmtl_n3d_plan_ops_t { validate, retain, release }`; the runtime
    never parses or mutates plan data; a rejected plan maps to `NVMTL_N3D_ERR_UNSUPPORTED`;
    retain/release are paired per recorded plan;
  - 3E resource layer: `nvmtl_n3d_resource_ops_t { validate, retain, release }`; resource handles
    are validated/reference-counted only via these callbacks (no 3E table in this module);
  - 3G completion/notification layer: `nvmtl_n3d_notify_ops_t { on_terminal }`, invoked exactly
    once per terminal command buffer outcome (`OK` or negative status, with submission id; `seq == 0`
    when not accepted by the queue).

### Command buffer state machine

`CREATED -> RECORDING -> RECORDED -> COMMITTED -> COMPLETED | ERROR`

| Operation | Allowed state | Notes |
|---|---|---|
| `cmdbuf_begin` | `CREATED` | fails closed with `DEVICE_LOST` when the device is lost |
| `cmdbuf_record` | `RECORDING` | validates/retains plan + resource handles; first failure sets sticky status |
| `cmdbuf_fail` | `CREATED`, `RECORDING`, `RECORDED` | records a frontend error; first error is kept |
| `cmdbuf_end` | `RECORDING` | empty buffer without sticky error rejected with `ERR_STATE`; sticky error transitions to `RECORDED` and is returned |
| `cmdbuf_commit` | `RECORDED` only | repeated commit/commit from any other state returns `ERR_STATE`, no submit callback and no sequence; queue full returns `ERR_BUSY` and leaves the buffer `RECORDED` (retryable); sticky/lost/provider failure transitions to `ERROR`, releases retained refs, notifies 3G with `seq == 0` |
| `queue_complete` | accepted pending `seq` | strictly FIFO: `seq == last_completed_seq + 1`; duplicate/out-of-order/unknown/zero seq rejected with `ERR_STATE`/`ERR_INVALID`; `DEVICE_LOST` status latches device loss and fails remaining pending buffers in FIFO order |

Concurrency and destruction:
- All entry points and callbacks are serialized by a recursive runtime mutex; injected submit
  callbacks are invoked in sequence order, so concurrent commits on one queue have unique strictly
  ascending sequences and FIFO submit invocation. Callbacks may reenter the runtime on the same
  thread but must not block waiting on another thread that calls the runtime.
- `cmdbuf_destroy` invalidates the handle immediately; an uncommitted/terminal buffer releases
  immediately (deferred to the outer call when reentrant), while a pending submission keeps its
  internal record until completion/failure and still reports its original handle to 3G.
- `queue_destroy` returns `ERR_BUSY` while pending submissions or live command buffer handles
  remain; `device_destroy` returns `ERR_BUSY` while any queue handle is live. Repeated destroy and
  stale-handle calls return `ERR_STALE`; object slots are reused with a new generation.

## 3. Adapters and integration points

### 3.1 Metal frontend adapter (`nvmtl_n3d_metal_adapter.{h,c}`)

- Real compilable C ABI entry; includes the existing production headers
  `nvmtl_air_compute_capture.h`, `nvmtl_air_render_capture.h` and `nvmtl_g2_backend_ops.h`.
- `nvmtl_n3d_metal_adapter_create()` builds a core device whose injected submit provider is the
  caller-supplied `nvmtl_n3d_metal_submit_fn_t` (stored in the adapter; no ObjC runtime required).
- `nvmtl_n3d_metal_status_from_compute/render/g2_backend()` map production strict-capture and stage
  3A status enums into `nvmtl_n3d_status_t`; reverse `_to_*` helpers map back into the production
  domains.
- `nvmtl_n3d_metal_adapter_record_capture()` is the strict commit handoff:
  - `capture_status == 0` (`NVMTL_AIR_*_OK`): records the 3F immutable plan handle, 3E resource
    handles and frontend token into the runtime command buffer;
  - non-zero production capture error: maps it and poisons the command buffer via
    `nvmtl_n3d_cmdbuf_fail()`, so commit propagates the error through 3G with no submit callback and
    no queue sequence;
  - malformed record descriptors are rejected with `ERR_INVALID`; command-buffer state errors are
    returned unchanged.
- **Integration point for the Metal frontend:** the existing strict `NVMTLCommandBuffer` commit path
  (`GPU submission disabled in strict mode`) can keep its offline validation and, when a standalone
  execution path is enabled, create the runtime queue/command buffer, record each validated
  render/compute capture through this entry with the 3F plan handle, and call
  `nvmtl_n3d_cmdbuf_commit()`. The default strict frontend file is not modified by this item.

### 3.2 2N standalone build adapter (`nvmtl_n3d_standalone_adapter.{h,c}`)

- Real compilable entry that links the core against the production pure-C standalone modules
  `src/nmplugin/nvmtl_native_device.c` and `src/nmplugin/nvmtl_native_cmdsched.c` (no Vulkan/RADV,
  no IOKit, no LLVM).
- Injected encode callback `nvmtl_n3d_standalone_encode_fn_t` converts a runtime submission request
  (immutable plan handle + payload + resources) into the production `nvmtl_native_submit_desc` shape
  (PM4 IB dwords, referenced generation-tagged BO handles, optional dependency fields). The adapter
  overwrites `queue_kind`, `callback` and `user_ctx` with its runtime identity bridge and calls
  `nvmtl_native_cmdsched_submit()`; submit failure propagates as a `nvmtl_n3d_status_t`.
- The production scheduler's completion callback forwards the runtime queue id + sequence into
  `nvmtl_n3d_queue_complete()`. `nvmtl_n3d_standalone_adapter_poll()` drives
  `nvmtl_native_cmdsched_poll_completions()` and latches runtime device loss when the production
  scheduler reports a fatal poll error (for example after device quarantine), failing pending
  command buffers in FIFO order.
- 3E/3F/3G tables from the adapter config are forwarded unchanged to the core device config.
- **Integration point for 2N:** the 2N standalone build owns creation of the production
  device/scheduler, supplies its plan→IB encoder, creates runtime queues/command buffers via the
  adapter device handle, commits, and polls via this adapter.

## 4. Files added

- `src/native/runtime/nvmtl_n3d_runtime.h` — unified C ABI, handles, statuses, callback tables,
  Device/Queue/CommandBuffer API.
- `src/native/runtime/nvmtl_n3d_runtime.c` — implementation (object ledger, state machines, queue
  FIFO, injected submit/completion, loss drain, recursive locking).
- `src/native/runtime/nvmtl_n3d_metal_adapter.h/.c` — Metal frontend adapter and status mapping.
- `src/native/runtime/nvmtl_n3d_standalone_adapter.h/.c` — 2N standalone production adapter.
- `tests/test_item331_native_runtime.c` — core state machine, repeated submit, concurrency, loss,
  destruction, negative tests using injected callbacks (mock 3E/3F/3G).
- `tests/test_item331_standalone_link.c` — real production module link test with mock transport.
- `tests/test_item331_metal_adapter.c` — Metal adapter status mapping and capture handoff test,
  linked with production stage 3A modules.
- `tests/test_item331_native_runtime.py` — reproducible build, normal + ASan/UBSan runs, C11/C++17/
  Objective-C header smoke, source/symbol/dependency/link audits.
- `tests/run_item331_native_runtime.sh` — offline runner (`nice -n 15`, single-threaded).
- `docs/item331-native-runtime-core.md` — this record.

## 5. Verification (CPU-only; no hardware claim)

```sh
nice -n 15 sh tests/run_item331_native_runtime.sh
```

The runner builds sequentially in a temporary directory and reports:
- `Item331 native runtime core: 1638 checks, 0 failures` (injected submit callbacks, mock
  plan/resource/notify layers; includes 4-thread × 20 shared-queue concurrent commits, concurrent
  repeated commit race, concurrent destroy race, 4-thread × 25 queue/cmdbuf churn, state-machine
  and error-propagation negatives);
- `Item331 standalone production link: 117 checks, 0 failures` (real `nvmtl_native_device.c` +
  `nvmtl_native_cmdsched.c` modules, mock transport, PM4 framing validation, pin/unpin, poll,
  quarantine propagation; 2N adapter);
- `Item331 metal adapter: 164 checks, 0 failures` (production strict-capture and stage 3A status
  mapping, capture record/fail propagation, injected Metal submit callback, linked stage 3A module);
- the same three suites rebuilt with ASan + UBSan and rerun;
- symbol audits: our production objects export only `_nvmtl_n3d_*` symbols; undefined symbols are
  restricted to libc/pthread and explicitly allowed production native/G2 symbols; no forbidden
  Vulkan/RADV/Turnip/LLVM/translator/IOKit/dlopen/subprocess symbols; test binaries depend only on
  system runtime libraries (`otool -L`);
- real-module link evidence: the standalone binary resolves `nvmtl_native_cmdsched_submit`,
  `nvmtl_native_cmdsched_poll_completions`, `nvmtl_native_device_create` and
  `nvmtl_native_device_quarantine`; the Metal binary resolves `nvmtl_g2_backend_status_name`.

## 6. Limitations / not claimed

- **Injected tests vs production capability:** the core state-machine/concurrency/negative tests use
  injected submit callbacks and mock 3E/3F/3G layers; they prove the runtime boundary, not GPU
  execution. The standalone link test executes the real production device/cmdsched code paths but
  with the deterministic in-memory mock transport (no IOKit, no hardware GPU, no live submission).
  The Metal adapter is compiled and tested against real production headers/status types with an
  injected submit callback; the production Objective-C frontend is not rewired in this item and no
  Metal framework or live GPU run is claimed.
- No resource table, immutable-plan planner or fence/sync engine is implemented here (owned by
  3E/3F/3G respectively). No Vulkan/Turnip/RADV, metal2vulkan, libLLVM or translator dependency is
  added; no Rust code is added.
- This is not full-driver acceptance. Hardware acceptance, deployment, live submission and merging
  are outside the offline evidence in this record.
