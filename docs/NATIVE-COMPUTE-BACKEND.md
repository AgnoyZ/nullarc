# Native Compute Backend — Stage 0 routing and Stage 1 PM4 foundation

Status: **offline design + prototype + unit tests only.** Nothing in this
document has been run on hardware, no GPU work is submitted, no kext, bundle,
AuxKC or `NMTrustList.kext` is touched, and `kKextBuild` stays at **36**.

> **Stage 1B hang — resolved offline, not yet re-run on hardware.** The first
> Stage 1B live probe hung the 780M (`debug.phx_hang_kills 0 -> 2`, WindowServer
> watchdog reboot, `Kernel-2026-12-15-192608.panic`). The cause was an emitter
> bug that wrote its addresses into packet headers, desynchronising the CP; it
> is diagnosed and fixed offline in §3A, with byte-exact and CP-packet-walk
> regression tests. **No hardware re-run has been authorized or performed.**

Two stages are described:

- **Stage 0** — a dual-backend *routing* layer inside `NVMTLDriver` that can
  send compute work to either the existing RADV path or a future native path.
  The default is `radv` and Stage 0 changes no behaviour at all.
- **Stage 1** — the offline foundation of the native backend: an RDNA 3
  (`gfx1103`) compute PM4 encoder, a Wave32 hard interlock, a shader handoff
  struct, and a transport abstraction with an in-memory mock. Stage 1 emits
  bytes into a buffer; it never reaches a device.

---

## 0. What was audited, and what it changes about the plan

The task brief named several files. What actually exists matters more than the
names, so this section records the ground truth the rest of the document is
built on.

| Briefed item | Reality in this tree |
| --- | --- |
| `src/nmplugin/nvmtl_vk.h` / `nvmtl_vk.c` | Present. `nvmtl_vk.c` is 8,980 lines and is `#include`d by `NVMTLDevice.m` (line 2656), so it is *not* a separate translation unit. Compute entry points are `nvmtl_vk_compute_pipeline_create`, `nvmtl_vk_cmd_dispatch`, `nvmtl_vk_cmd_dispatch_threads`, `nvmtl_vk_cmd_dispatch_indirect_tg`. |
| `nvmtl_wave_size.h` | Present and already the single source of truth for wave pinning. `nvmtl_wave_parse` / `nvmtl_wave_pin` / `nvmtl_nn_allow_process` are pure and device-free — the native interlock reuses them rather than re-deriving the rules. |
| `nvmtl_app_profile.h` | Present, pure C, with a strict bounded parser. The future `app-profiles.conf` hook for backend selection belongs here, and is *not* wired in Stage 0. |
| `src/uapi/r3n_user_client.{h,cpp}` | Present. `R3nUserClient` already models `bo_create` / `gem_va` / `ctx_create` / `submit_cs` / `wait_seq` and is C++ with `std::map`. The native transport adapter targets this interface. |
| `src/winsys/radv_r3n_winsys.{h,cpp}` | Present. This is the RADV-side winsys, i.e. the *existing* backend, not a native one. |
| Existing PM4 constants in `src/amd/`, `src/phxbringup/` | **No gfx11 compute register or PM4 packet constants exist anywhere in the tree.** What does exist and *is* hardware-validated: the ring submission packets in `src/phxbringup/core/sched/submit.cpp`, the compute ring preamble in `tools/phxctl/mesboot.c`, and the gfx11 dispatch IB in `tools/upstream34_layout/ib_preamble_packets.h`. Those three are the authority this document was checked against, and the new encoder reproduces their bytes exactly (see §2.4). |

### 0.1 A correction to the brief: Wave32 is not a `COMPUTE_PGM_RSRC1` field

The brief asked for "`COMPUTE_PGM_RSRC1` / `RSRC2` / `RSRC3` Wave32 legality
checks". On `gfx1103` there is **no wave-size field in any of the three PGM
RSRC registers**. The full gfx11 field list, from `gc_11_0_0_sh_mask.h`, is:

- `COMPUTE_PGM_RSRC1`: VGPRS, SGPRS, PRIORITY, FLOAT_MODE, PRIV, DX10_CLAMP,
  IEEE_MODE, BULKY, FP16_OVFL, WGP_MODE, MEM_ORDERED, FWD_PROGRESS.
- `COMPUTE_PGM_RSRC2`: SCRATCH_EN, USER_SGPR, TRAP_PRESENT, TGID_X/Y/Z_EN,
  TG_SIZE_EN, TIDIG_COMP_CNT, EXCP_EN_MSB, LDS_SIZE, EXCP_EN.
- `COMPUTE_PGM_RSRC3`: SHARED_VGPR_CNT, INST_PREF_SIZE, TRAP_ON_START,
  TRAP_ON_END, IMAGE_OP.

The hardware selects the wave size with **`COMPUTE_DISPATCH_INITIATOR.CS_W32_EN`,
bit 15** (`S_00B800_CS_W32_EN`), which RADV sets in
`radv_cmd_buffer.c:15834` from `shader->info.wave_size == 32`.

Writing a "wave32 bit" into RSRC1 would set `BULKY` (bit 24) or land in
reserved space and silently corrupt the dispatch. The interlock therefore
enforces wave32 in the two places the hardware actually reads:

1. `COMPUTE_DISPATCH_INITIATOR.CS_W32_EN` — emitted from the shader's declared
   wave size, never inferred.
2. The VGPR encoding, which is wave-size dependent: `(vgprs - 1) / (wave32 ? 8 : 4)`.

A shader that declares wave64 while the process is an NN/MPS/Espresso process
is refused before any dword is emitted.

### 0.2 A second correction: `SET_SH_REG` carries a register *index*, not an address

`PKT3_SET_SH_REG` (opcode `0x76`) takes
`(R_00Bxxx - SI_SH_REG_OFFSET) >> 2` with `SI_SH_REG_OFFSET == 0xB000`. The
gfx11 compute offsets are the `0x1b..` MMIO indices in
`gc_11_0_0_offset.h`; they are **not** the `R_00Bxxx` form. Both are recorded
in the header so neither can be mistaken for the other.

---

## 1. Stage 0 — dual-backend routing contract

### 1.1 Selection precedence (fail-closed)

Evaluated once per process, in this exact order. The first rule that fires
wins; there is no fallthrough and no default-on.

| # | Condition | Result |
| --- | --- | --- |
| 1 | `getprogname()` is `WindowServer` | **`radv`**, unconditionally |
| 2 | `getprogname()` is in the render/graphics/video exclusion set | **`radv`**, unconditionally |
| 3 | `NVMTL_COMPUTE_BACKEND` unset, empty, or any value other than the two below | **`radv`** |
| 4 | `NVMTL_COMPUTE_BACKEND=radv` | **`radv`** |
| 5 | `NVMTL_COMPUTE_BACKEND=native` **and** the process is eligible **and** the native backend initialised | **`native`** |
| 6 | `NVMTL_COMPUTE_BACKEND=native` but any eligibility check fails | **`radv`** + a structured refusal reason |

Rules 1 and 2 are evaluated *before* the environment is read, so no
environment value can move `WindowServer` off `radv`. This is the same
belt-and-suspenders shape as `nvmtl_nn_allow_process`, where the W32 interlock
is checked after the allow-list rather than instead of it.

Unknown values fail closed to `radv`. `native` is never a default and never a
fallback target: a process that does not ask for it cannot reach it.

### 1.2 Hard exclusion of non-compute and video work

The following are pinned to `radv` regardless of the environment value:

- `WindowServer` (the desktop compositor — a routing mistake here is a
  black screen, not a wrong number).
- Any process in the render / graphics / RT exclusion list.
- The video encoder and decoder paths. `nvmtl_video_decode_gate.h` already
  gates VCN on `vendor_id == 0x1002` and `progname != "WindowServer"`; the
  native backend has no VCN path at all in Stage 1, so video work is excluded
  by construction as well as by policy.

The exclusion list is an exact-string match on `getprogname()`, matching how
every other per-process rule in this plugin works (see
`docs/NVMTL-APP-PROFILES.md`). No bundle identifier is consulted.

### 1.3 Capability gate

`NVMTL_COMPUTE_BACKEND=native` is necessary but not sufficient. The native
backend is used only when `nvmtl_native_compute_can_handle()` returns
`NVMTL_NATIVE_OK` for the dispatch. Stage 1 supports a deliberately narrow
subset; everything outside it falls back.

### 1.4 Fallback rule and diagnostics

Any unsupported feature falls back to `radv` **before** a command buffer is
built, with a counted, structured reason. There is no silent corruption path
and no crash path: the fallback decision is a pure function of the dispatch
description, so the same dispatch always takes the same path.

Fallback reasons (stable enum, one counter each):

| Reason | Meaning |
| --- | --- |
| `NVMTL_NATIVE_FALLBACK_DISABLED` | Backend not selected for this process |
| `NVMTL_NATIVE_FALLBACK_EXCLUDED_PROCESS` | `WindowServer` / render / video |
| `NVMTL_NATIVE_FALLBACK_TEXTURE` | Textures or samplers bound |
| `NVMTL_NATIVE_FALLBACK_NON_BUFFER_BINDING` | Anything not a plain storage/uniform buffer |
| `NVMTL_NATIVE_FALLBACK_INDIRECT` | Indirect dispatch |
| `NVMTL_NATIVE_FALLBACK_LDS_LIMIT` | `lds_bytes > 65536` |
| `NVMTL_NATIVE_FALLBACK_WAVE_SIZE` | Wave64 on an NN/MPS process |
| `NVMTL_NATIVE_FALLBACK_ISA_UNALIGNED` | ISA VA not 256-byte aligned |
| `NVMTL_NATIVE_FALLBACK_NOT_INITIALISED` | `native.init` failed |

Counters are per-process and monotonic. They exist so a future hardware run
can prove *which* dispatches moved and why, rather than inferring it from
output.

---

## 2. Stage 1 — native compute backend

### 2.1 Ops table

One narrow vtable, two implementations. The RADV implementation is a thin
forward to the existing `nvmtl_vk_*` functions, so the "existing path" is
literally the existing path — no logic is duplicated into a second copy that
could drift.

```c
typedef struct nvmtl_compute_backend_ops {
    int  (*init)(void);
    void (*shutdown)(void);
    int  (*pipeline_create)(const nvmtl_native_compute_shader *s, void **out);
    void (*pipeline_destroy)(void *p);
    int  (*buffer_create)(size_t size, uint32_t domain, nvmtl_native_buffer *out);
    int  (*buffer_import)(uint64_t gpu_va, size_t size, nvmtl_native_buffer *out);
    int  (*cmd_begin)(nvmtl_native_cmd *c);
    int  (*cmd_bind_pipeline)(nvmtl_native_cmd *c, void *p);
    int  (*cmd_bind_buffer)(nvmtl_native_cmd *c, uint32_t slot, const nvmtl_native_buffer *b, size_t off);
    int  (*cmd_dispatch)(nvmtl_native_cmd *c, uint32_t gx, uint32_t gy, uint32_t gz);
    int  (*cmd_submit_and_wait)(nvmtl_native_cmd *c, uint64_t timeout_ns);
} nvmtl_compute_backend_ops;
```

In Stage 1 the `native` ops are implemented against the **mock transport**
only. The real `r3n_user_client` adapter is compiled and type-checked but is
never invoked by a test.

### 2.2 Shader ISA handoff boundary

`nvmtl_native_compute_shader` is the only thing the PM4 backend knows about a
shader. It carries no compiler types, so today's SPIR-V→ACO output and a
future `AIR → NIR → ACO` output both fit without touching the encoder:

```c
typedef struct {
    const void *isa;          /* ISA bytes, 256-byte aligned allocation */
    size_t      isa_bytes;
    uint64_t    isa_gpu_va;   /* where the ISA BO is mapped */
    uint32_t    vgpr_count;   /* total VGPRs (wave-size dependent encoding) */
    uint32_t    sgpr_count;
    uint32_t    lds_bytes;    /* 0..65536, aligned to 1024 before encoding */
    uint32_t    wave_size;    /* 32 or 64 — MUST be 32 for NN/MPS */
    uint32_t    tg_size[3];
    uint32_t    user_sgpr_count; /* 0..16 */
    uint32_t    rsrc1, rsrc2, rsrc3; /* pre-computed, re-validated here */
    uint32_t    resource_limits;
} nvmtl_native_compute_shader;
```

The encoder re-validates every field it consumes rather than trusting the
producer. A caller that hands in a wave64 shader with `CS_W32_EN` set, or
`vgpr_count == 0`, or an unaligned ISA VA, gets a refusal — not a packet.

### 2.3 The RDNA 3 (`gfx1103`) compute command stream

Emitted in this order. Every register index below is
`(R_00Bxxx - 0xB000) >> 2` and every value is checked against the field shifts
in `gc_11_0_0_sh_mask.h`.

| # | Packet | Register / field | Index | Value |
| --- | --- | --- | --- | --- |
| 1 | `PKT3_ACQUIRE_MEM` (0x58, n=6) | CP_COHER_CNTL | — | 0 |
| | | CP_COHER_SIZE | — | `0xffffffff` |
| | | CP_COHER_SIZE_HI | — | `0xffffff` |
| | | CP_COHER_BASE / _HI | — | 0 / 0 |
| | | POLL_INTERVAL | — | `0x0A` |
| | | GCR_CNTL | — | `0xC381` (GLI/GLK/GLV/GL1 inv, GL2 inv+wb) |
| 2 | `PKT3_SET_SH_REG` (0x76, n=1) | COMPUTE_PGM_LO | `0x20C` | `isa_gpu_va >> 8` |
| 3 | `PKT3_SET_SH_REG` | COMPUTE_PGM_HI | `0x20D` | `isa_gpu_va >> 40` |
| 4 | `PKT3_SET_SH_REG` | COMPUTE_PGM_RSRC1 | `0x212` | validated `rsrc1` |
| 5 | `PKT3_SET_SH_REG` | COMPUTE_PGM_RSRC2 | `0x213` | validated `rsrc2` |
| 6 | `PKT3_SET_SH_REG` | COMPUTE_PGM_RSRC3 | `0x228` | validated `rsrc3` |
| 7 | `PKT3_SET_SH_REG` | COMPUTE_RESOURCE_LIMITS | `0x215` | `resource_limits` |
| 8 | `PKT3_SET_SH_REG` | COMPUTE_NUM_THREAD_X | `0x207` | `tg_size[0]` |
| 9 | `PKT3_SET_SH_REG` | COMPUTE_NUM_THREAD_Y | `0x208` | `tg_size[1]` |
| 10 | `PKT3_SET_SH_REG` | COMPUTE_NUM_THREAD_Z | `0x209` | `tg_size[2]` |
| 11 | `PKT3_SET_SH_REG` | COMPUTE_USER_DATA_0..15 | `0x240..0x24F` | descriptors / BDA / push constants |
| 12 | `PKT3_DISPATCH_DIRECT` (0x15, n=3) | dim_x, dim_y, dim_z, initiator | — | see below |
| 13 | `PKT3_ACQUIRE_MEM` | as row 1 | — | post-dispatch visibility |
| 14 | `PKT3_RELEASE_MEM` (0x49, n=6) | EOP fence | — | see below |

`DISPATCH_DIRECT`'s fourth dword is `COMPUTE_DISPATCH_INITIATOR`:

- `COMPUTE_SHADER_EN` (bit 0) — always.
- `FORCE_START_AT_000` (bit 2) — always, because `COMPUTE_START_X/Y/Z` are
  not programmed.
- `ORDER_MODE` (bit 6) — always, matching RADV's `device->dispatch_initiator`.
- `CS_W32_EN` (bit 15) — set exactly when `wave_size == 32`.

`RELEASE_MEM` writes a 64-bit fence: GCR word
`SEQ | GL2_WB | GLM_INV | GLM_WB | CACHE_POLICY(3) | EVENT_TYPE(0x14) | EVENT_INDEX(5)`
= `0x06603514`, then `DATA_SEL(2)` = `0x40000000`, then the fence VA and the
64-bit sequence.

**The table above is the general Stage 1 builder, and it has never run on
hardware.** The only gfx11 compute dispatch this project has executed
successfully is the 78-dword packet in
`tools/upstream34_layout/ib_preamble_packets.h`. The Stage 1B live path
therefore does **not** use this builder: it drives `nvmtl_pm4_emit_verified_clear()`,
which reproduces that proven packet plus its proven 2-dword `0xffff1000` tail
(80 dwords total), with only the ISA, target and pattern patched in at fixed,
assert-checked offsets. The differences are deliberate and material:

| | General builder (§2.3) | Verified path (Stage 1B) |
| --- | --- | --- |
| Initiator | `COMPUTE_SHADER_EN \| FORCE_START_AT_000 \| ORDER_MODE \| CS_W32_EN` | **`0x1` only** (`COMPUTE_SHADER_EN`) |
| `COMPUTE_START_X/Y/Z` | not emitted | emitted as `0x222` |
| `DESTINATION_EN_SE0/2`, `REQ_CTRL`, `USER_ACCUM`, `SHADER_CHKSUM` | not emitted | emitted (`0x204`, `0x224`, `0x22A`, `0x216`/`0x219`) |
| `COMPUTE_TMPRING_SIZE` | emitted | emitted (`0x218 = 0`) |
| Tail | none | `0xffff1000, 0xffff1000` |
| `RELEASE_MEM` | in-IB fence | **not** in the IB; the queue's own fence retires the submit |

The verified path's initiator is `0x1` because that is what hardware proved;
the unproven `CS_W32_EN`/`ORDER_MODE` bits are not gambled on the GPU driving
the live display. See §3A for the offset bug that hung the first attempt.

### 2.4 Verification of the encoder against hardware-validated bytes

The `gfx11` constants were not taken on trust. Three independent checks:

1. **Register indices** were derived as `(R_00Bxxx - 0xB000) >> 2` and compared
   against the preamble in `tools/upstream34_layout/ib_preamble_packets.h`,
   which is a hardware-validated gfx11 dispatch IB. All twelve indices match:
   `0x207/0x208/0x209/0x20C/0x20D/0x212/0x213/0x215/0x218/0x228/0x240/0x244`.
2. **The `ACQUIRE_MEM` GCR word `0xC381`** decodes from the Linux field shifts
   to exactly the value the working compute ring uses in
   `tools/phxctl/mesboot.c`.
3. **The `RELEASE_MEM` GCR word `0x06603514`** decodes from
   `PACKET3_RELEASE_MEM_GCR_*` to exactly `kFenceGcr` in
   `src/phxbringup/core/sched/submit.cpp`.

The unit tests assert all three of these equalities, so a future edit that
drifts a constant fails offline instead of on the GPU.

### 2.5 Wave32 hard interlock

Enforced in the encoder, before the first dword is written:

1. `wave_size` must be 32 or 64. Anything else is refused.
2. If the shader is an NN/MPS/Espresso shader (the caller declares it, and the
   process must already have passed `nvmtl_nn_allow_process`), `wave_size`
   **must** be 32. Wave64 is refused with `NVMTL_PM4_ERR_WAVE64_NN`.
3. `CS_W32_EN` is derived from `wave_size`, never from a caller-supplied bit.
4. VGPR encoding uses the wave-size-dependent divisor, so a wave32 shader
   cannot silently get a wave64 VGPR allocation.
5. `tg_size` must be a whole number of subgroups when `wave_size == 32` and
   the threadgroup is larger than one wave, matching `nvmtl_wave_pin`'s rule.

The rules come from `nvmtl_wave_size.h`; the interlock calls the same helpers
so the two paths cannot disagree about what is legal.

### 2.6 PhxBringup UAPI reuse

The native transport is defined against `R3nUserClient`'s operations, mapped
one-to-one:

| Native need | `R3nUserClient` call |
| --- | --- |
| Allocate a BO | `bo_create(r3n_gem_create_in, handle, size)` |
| Map into GPUVM | `gem_va(r3n_gem_va{op=MAP, flags=READABLE\|WRITEABLE\|EXECUTABLE})` |
| Create a compute context | `ctx_create(ctx_id)` |
| Submit an IB | `submit_cs(r3n_cs_in{ibs[0].ip_type=1}, seqno)` |
| Wait for completion | `wait_seq(seqno, timeout_ns, retired)` |

The transport interface is a five-function vtable, so the mock and the real
adapter are interchangeable and the encoder never sees either.

---

## 3. Stage 1B — live verification plan (NOT authorized, NOT done here)

This is the sequence for a later, separately-approved step. It requires **zero**
`NVMTLDriver.bundle` swap: a standalone binary links the encoder and the real
transport directly and talks to `PhxBringup` on the compute queue.

1. **Preconditions.** Live state captured first (`kextstat`,
   `ioreg -rn PhxBringup`, `ioreg -rn PhxAccel`, `sysctl debug.phx*`), and the
   staged control must reproduce the live binary byte-for-byte before any
   delta. Owner approval is required before any of the steps below.
2. **Hello + query.** Open the service, `hello`, `query_info`; confirm
   `ip_version_rev == 3`, `cu_count == 12`.
3. **BOs.** Allocate 3 storage BOs (A, B, C), 1 ISA BO (256-byte aligned), and
   1 IB BO; map all five into GPUVM.
4. **vecadd.** Encode a 256-thread `vecadd` dispatch with a wave32 ISA, submit
   on the compute queue, wait on the fence, and read C back on the CPU.
5. **Wave32 reduction.** A 1024-element subgroup reduction, wave32, verified
   against a CPU reference.
6. **Failure containment.** Every refusal path is exercised first on the mock
   and then, where safe, on hardware: unaligned ISA VA, LDS over 64 KiB, zero
   dimension, wave64-on-NN.
7. **Rollback.** The binary is a leaf process; killing it releases the BOs.
   No kext, no bundle, no AuxKC entry is modified at any point.

Stage 1B is **not** authorized by this document and is not implemented here.

---

## 3A. Stage 1B root cause: the packet-offset desync (fixed offline)

The first Stage 1B attempt hung the live 780M. `debug.phx_hang_kills` moved
`0 -> 2`, WindowServer's 120 s watchdog fired, and the machine rebooted
(`Kernel-2026-12-15-192608.panic`). The cause was found entirely offline and
is a **dword-offset bug in the emitter**, not a defect in the packet itself.

### 3A.1 What went wrong

`nvmtl_pm4_emit_verified_clear()` copies the hardware-proven 78-dword packet
from `tools/upstream34_layout/ib_preamble_packets.h` and then patches three
inputs into it. The first version patched them at offsets counted by eye:

| Field | Written at (bug) | Correct offset | Proven dword |
| --- | --- | --- | --- |
| `COMPUTE_PGM_LO` (`isa >> 8`) | 15 | **38** | `[36] 0xC0027602, [37] 0x20C, [38] value, [39] value` |
| `COMPUTE_PGM_HI` (`isa >> 40`) | 16 | **39** | as above |
| `USER_DATA_0` (`target`) | 41 | **60** | `[58] 0xC0047602, [59] 0x240, [60] value, ...` |
| `USER_DATA_1` (`target >> 32 \| 0x100000`) | 42 | **61** | as above |
| `USER_DATA_4..7` (pattern) | 45..48 | **66..69** | `[64] 0xC0047602, [65] 0x244, [66..69] values` |

Of those eight wrong offsets, three landed on a **packet header** (dwords 16
and 46) or a register index, not on a payload.

Dword **16** is the **header** of the `SET_SH_REG` packet that programs
`COMPUTE_PGM_RSRC3` (`0xC0017602`), and dword **46** is the **header** of the
packet that programs `COMPUTE_NUM_THREAD_X`. Writing `isa >> 40` over dword 16
left the following dword — the register index `0x222` — where the CP expected a
packet header. The CP decoded `0x00000222` as a **PKT0 NOP with a count of
`0x0222` = 546 dwords** and skipped 546 dwords of an 80-dword IB, i.e. **484
dwords past its end**, into the zeroed arena. From there it lost packet
alignment and never reached `DISPATCH_DIRECT` or the queue's `RELEASE_MEM`.

The exact overrun depended on the ISA VA: with a high VA in the live probe's
upper-half range (`0x4021_3450_0000`), `isa >> 40 = 0x40`, and the CP decoded
dword 16 as a PKT0 NOP with a count of 64 instead — a different overrun, the
same failure. Either way the submission never retired; `hangTick` killed the
waves (`debug.phx_hang_kills 0 -> 2`) and the watchdog rebooted.

The packet bytes were always correct. Only the offsets the emitter wrote into
them were wrong, and three of the eight were packet headers.

### 3A.2 The fix

1. **Offsets are an enum in the header**, `NVMTL_VC_PGM_LO_VALUE` … `NVMTL_VC_PATTERN`,
   derived from the packet layout in `ib_preamble_packets.h`, not counted.
2. **Compile-time assertions** in `nvmtl_pm4_compute.c` require the fields to be
   bracketed by their own headers and register indices (`[36]/[37]` before the
   PGM value, `[58]/[59]` before `USER_DATA_0`, `[64]/[65]` before the pattern),
   that the pattern ends before `DISPATCH_DIRECT`, and that the initiator is the
   last dword. A miscount is now a build failure, not a GPU hang.
3. **The proven 80-dword submission.** `phxGfx11DispatchCommands` emits 78 dwords,
   and its caller (`ib_preamble_probe.cpp`) appends two `0xffff1000` NOP dwords
   before submitting `sizeof(packets[0])` = 320 bytes. The emitter now produces
   the same **80** dwords: the 78 proven packet dwords plus the proven
   `0xffff1000` tail. `0xffff1000` is `PKT3(PKT3_NOP, 0x3FFF)`, the CP's
   "NOP to end of IB" terminator.
4. **The proven generator's guard, reproduced exactly.** The ISA must be 256-byte
   aligned, the target 16-byte aligned, the ISA's 4096 bytes and the target's
   1024 bytes must both fit under the 48-bit GPUVM limit, and the two regions
   must not overlap. The old emitter compared only the *start* addresses against
   `1 << 48`, so an ISA or output straddling the limit was accepted.
5. **The live probe gates on a CP packet walk.** Before submitting,
   `native_compute_probe` decodes the encoded IB with the CP's own packet rules
   and refuses to submit unless it walks cleanly, reaches `DISPATCH_DIRECT`, ends
   on the proven terminator, and is exactly 80 dwords. A desynced IB can no
   longer reach the hardware.

### 3A.3 What now proves it offline

- `tests/test_native_compute_backend.c` carries the proven packet **verbatim**
  (not `#include`d), asserts the emitter's reference table equals it dword for
  dword, and asserts a real dispatch equals the proven generator's output on
  **all 80 dwords** with no field skipped.
- A **CP packet walker** decodes the emitted IB exactly as the CP does and
  requires it to consume the IB with no overrun, reach `DISPATCH_DIRECT`, and
  end on the terminator. A second walk over just the 78-dword packet must end
  exactly on `DISPATCH_DIRECT`.
- The **bug is reproduced** in the test: clobbering a packet header makes the
  walk leave the IB, so the regression is pinned, not merely described.
- `make native-compute-probe-dry-run` runs `native_compute_probe --dry-run`,
  which encodes, dumps and walks the IB and returns **before the first IOKit
  call** — zero device access, zero GPU submit.
- An independent offline check compiles `ib_preamble_packets.h`'s
  `phxGfx11DispatchCommands` beside the emitter and confirms the two produce
  identical 80-dword submissions.

None of this authorizes a hardware run. The gate proves the bytes; a live
submission still needs the preconditions in §3 and explicit owner approval.

---

## 4. What Stage 0 + Stage 1 deliberately do not do

- No change to the default `radv` behaviour. With `NVMTL_COMPUTE_BACKEND`
  unset, the routing layer returns `radv` and the existing code path runs
  unchanged.
- No change to `kKextBuild` (stays 36), `PhxBringup`, or any kext source.
- No GPU submission. The `native` ops are wired to the mock transport only.
- No `app-profiles.conf` hook. The struct field exists for a later stage; the
  parser is not extended here.
- No texture, sampler, indirect-dispatch, or non-buffer binding support.
