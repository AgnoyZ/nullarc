# Native Compute Backend — Stage 0 routing, Stage 1 PM4 foundation, Stage 1C Wave32 compute, Stage 2 batch engine

Status: **Stage 1B, Stage 1C and Stage 2 Phase 2 all verified live on the 780M
(2026-12-15).**
The 80-dword proven dispatch executed on the Radeon 780M, produced a bit-exact
256/256-dword constant-fill readback, and retired 50 consecutive submissions
with **zero** fault counters moving and WindowServer unchanged (§3B). Stage 1C
extracts verified gfx1103 Wave32 ISA and `COMPUTE_PGM_RSRC1/2/3` from the
project's own live RADV/ACO compiler, encodes a general multi-buffer dispatch,
and ran both kernels bit-exactly on the 780M with zero fault counters moving
(§5.7). No kext, bundle, AuxKC or `NMTrustList.kext`
is touched by any of this, and `kKextBuild` stays at **36**.

> **Stage 1B hang — resolved offline, then verified live.** The first Stage 1B
> live probe hung the 780M (`debug.phx_hang_kills 0 -> 2`, WindowServer watchdog
> reboot, `Kernel-2026-12-15-192608.panic`). The cause was an emitter bug that
> wrote its addresses into packet headers, desynchronising the CP; it is
> diagnosed and fixed in §3A, with byte-exact and CP-packet-walk regression
> tests. The corrected probe was then run live under owner approval and passed
> (§3B) with no fault counters moving.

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

## 3. Stage 1B — the live probe

A standalone binary links the encoder and the real `PhxBringup` transport
directly and talks to the compute queue. It requires **zero**
`NVMTLDriver.bundle` swap.

The shape of the run:

1. **Preconditions.** Live state captured first (`ioreg -rn PhxBringup`,
   `sysctl debug.phx*`), and the staged control must reproduce the live binary
   byte-for-byte before any delta. Owner approval is required.
2. **Offline gate first.** `native_compute_probe --dry-run` must encode the
   proven 80-dword IB and pass the CP packet walk before any live submit.
3. **BOs.** One 16 KiB arena BO (GTT, CPU-mappable), mapped into GPUVM with
   READABLE|WRITEABLE|EXECUTABLE: the ISA at offset 0, the IB at 0x1000, the
   1024-byte output at 0x2010.
4. **Constant-fill clear.** The proven dispatch is submitted once, the fence is
   waited on, and the output is compared bit-for-bit against the pattern.
5. **Fault gate.** The five `debug.phx*` counters and the WindowServer PID are
   re-read **after the first submit and after every later one**; any movement
   aborts the run immediately instead of letting the remaining submissions
   follow.
6. **Latency.** A bounded loop of the same dispatch, reporting the median
   submit-to-fence time.
7. **Rollback.** The binary is a leaf process; it unmaps the CPU view and GPUVM
   range and frees the BO. No kext, no bundle, no AuxKC entry is modified.

Stage 1C (vecadd, a wave32 reduction, an assembler-produced ISA) is **not**
implemented here: the proven shader is a constant-fill clear that takes no
buffer inputs.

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

The gate proves the bytes; it does not authorize a hardware run. The live run
below was performed separately, under explicit owner approval.

---

## 3B. Stage 1B live 780M evidence (2026-12-15)

The corrected probe was run live on the Radeon 780M under owner approval
(Option 1 on Item 89), unprivileged, after Item 90's reboot left a healthy full
M2 desktop.

### 3B.1 Conditions

| | |
| --- | --- |
| Host state | Full M2 desktop, `kextstat` clean, `phx-build = 36` |
| Privilege | euid **501** (unprivileged; `IOServiceOpen(PhxBringup, PHXN_UC_TYPE)` succeeds as an ordinary user) |
| Offline gate | `native_compute_probe --dry-run` exit 0; emitter == `phxGfx11DispatchCommands` on **80/80** dwords; CP packet walk PASS (`DISPATCH_DIRECT` at dword 73, clean terminator) |
| Arena | One 16 KiB GTT BO at `va=0x10000`, CPU-mappable, mapped READABLE\|WRITEABLE\|EXECUTABLE |
| Dispatch | The proven 80-dword IB, initiator `0x1`, 1x1x1 grid, pattern `7800c0de 13579bdf 2468ace0 c001d00d` |

### 3B.2 Results

```
before: WindowServer=204 phx_pm_errors=0 phx_hang_kills=0 phx_soft_resets=0
        phx_uma_vram_faults=0 phxfb_zc_faults=0
PhxBringup: opened, context=1
arena: handle=1 va=0x10000 size=16384
encoded: 80 dwords (80 expected: 78 packet + 2 tail), initiator=0x1
submit: seq=72273 retired, first submit-to-fence 0.114 ms
readback: 256/256 dwords match, 0 mismatches
latency: 50/50 submissions, median 0.109 ms, min 0.090 ms, max 0.149 ms
teardown: arena freed
after : WindowServer=204 phx_pm_errors=0 phx_hang_kills=0 phx_soft_resets=0
        phx_uma_vram_faults=0 phxfb_zc_faults=0
RESULT: PASS - 256 dwords bit-exact, 50 submissions, median 0.109 ms, 0 faults,
        WindowServer unchanged
```

| Check | Result |
| --- | --- |
| Readback, single-shot constant-fill clear | **256/256 dwords bit-exact**, 0 mismatches |
| Submissions | **50/50** retired |
| Submit-to-fence, median | **0.109 ms** (min 0.090, max 0.149) |
| First submit-to-fence | 0.114 ms |
| `debug.phx_pm_errors` | 0 → 0 |
| `debug.phx_hang_kills` | 0 → 0 |
| `debug.phx_soft_resets` | 0 → 0 |
| `debug.phx_uma_vram_faults` | 0 → 0 |
| `debug.phxfb_zc_faults` | 0 → 0 |
| WindowServer PID | 204 → 204 (unchanged) |
| Exit code | **0** |

The fault counters were re-read after the first submission and after **every**
later one, so a fault would have stopped the run rather than allowing the
remaining submissions to follow it.

### 3B.3 What this proves, and what it does not

**Proves:** the Stage 1B emitter produces an IB the gfx1103 compute queue
executes to completion on real hardware; the proven 80-dword packet (78 proven
dwords plus the `0xffff1000` tail) retires a fence and writes the expected
constant pattern bit-exactly; and the fix for the §3A desync holds under
repetition — 50 dispatches with no hang, no soft reset and no fault counter
movement.

**Does not prove:** anything about a dispatch with buffer inputs. The verified
shader is a constant-fill clear that reads its descriptor and pattern from
USER_DATA and takes no buffer bindings, so vecadd and reductions remain Stage
1C work that needs assembler-verified ISA. No driver, display or RADV path is
claimed by this run.

---

## 4. What Stage 0 + Stage 1 deliberately do not do

- No change to the default `radv` behaviour. With `NVMTL_COMPUTE_BACKEND`
  unset, the routing layer returns `radv` and the existing code path runs
  unchanged.
- No change to `kKextBuild` (stays 36), `PhxBringup`, or any kext source.
- No GPU submission from the driver. The `native` ops are wired to the mock
  transport only. The Stage 1B *probe* submits to the compute queue, but it is a
  standalone leaf binary (§3B), not a path any application or `NVMTLDriver`
  code takes.
- No `app-profiles.conf` hook. The struct field exists for a later stage; the
  parser is not extended here.
- No texture, sampler, indirect-dispatch, or non-buffer binding support.
- No buffer-input dispatch on hardware. The only verified shader is the
  constant-fill clear; vecadd and reductions are Stage 1C.

---

## 5. Stage 1C — gfx1103 Wave32 ISA extraction and the multi-buffer dispatch

Status: **verified live on the 780M (2026-12-15), under explicit owner
approval.** Both kernels ran on the Radeon 780M through the native PM4 path and
produced bit-exact results with zero fault counters moving (§5.7). The ISA and
the hardware configuration were extracted from the project's own live RADV/ACO
compiler and every byte was verified offline first (§5.1–§5.6).

### 5.1 Why the ISA is extracted rather than assembled

Hand-writing GFX11 machine code is not an option here. A single wrong opcode or
field on the ring that drives the display is a GPU hang, which is exactly the
class of failure Stage 1B already produced once (§3A). The project already
ships a working gfx1103 compiler — the live `libvulkan_radeon.dylib` — so the
kernels are compiled by it and the result is read back out of the driver's own
serialized pipeline cache.

The extraction has two halves and they cross-check each other:

| Half | Tool | What it does |
| --- | --- | --- |
| Producer | `tools/radv_isa_extract.c` | Creates a VkInstance/device/pipeline, compiles one SPIR-V module with `RADV_PERFTEST=cswave32` and `VK_PIPELINE_CREATE_CAPTURE_INTERNAL_REPRESENTATIONS_BIT_KHR`, then writes `vkGetPipelineCacheData()` and the driver's `VK_KHR_pipeline_executable_properties` statistics to disk. |
| Parser | `tools/radv_isa_extract.py` | Walks the cache blob with the exact layout Mesa writes, decodes `struct radv_shader_binary_legacy` into ISA + `COMPUTE_PGM_RSRC1/2/3` + register counts + the user-SGPR ABI, and **fails hard** if any field disagrees with the driver's own statistics. |

The producer creates **no queue and submits no GPU work**. `vkCreateComputePipelines`
runs ACO on the CPU; `vkGetPipelineCacheData` serializes host memory. No BO is
allocated, no IOKit call is made, and `PhxBringup` is not opened. That is what
makes this step safe to run on the machine driving the panel.

The cache layout was not guessed. It is the one `vk_pipeline_cache.c` and
`radv_pipeline_cache.c` write, and the parser is checked against the driver's
statistics precisely so that a layout change fails loudly rather than producing
a plausible-looking wrong ISA:

- a 32-byte `vk_pipeline_cache_header` (header_size, header_version = 1,
  vendor 0x1002, device, 16-byte UUID), then a `uint32` object count;
- per object: `int32 type`, `uint32 key_size`, `uint32 data_size`, the key, the
  data 8-byte aligned;
- the shader object's data is `struct radv_shader_binary_legacy`, whose `data[]`
  is stats | code | symbols | ir | disasm | debug_info in that order.

The ISA is located by structure, not by a fixed offset: it is the dword run
that ends in `s_endpgm` and whose length is the `exec_size` declared 0x14 bytes
before its start, with the IR and disassembly sizes checked to fit the blob.
The extracted length is then compared with the driver's own `Code size`
statistic, so the two must agree byte for byte.

### 5.2 The two kernels

`tools/native_compute_kernels/vecadd_u32.comp` and
`wave32_reduce_u32.comp` are the reference kernels. Their extracted headers are
checked in as `src/nmplugin/nvmtl_gfx1103_vecadd_u32.h` and
`nvmtl_gfx1103_reduce_u32.h`; regenerate them with `make radv-isa-extract`.

| | `vecadd_u32` | `wave32_reduce_u32` |
| --- | --- | --- |
| Source | `C[tid] = A[tid] + B[tid]` for `tid < count` | 64-thread LDS tree reduction with barriers, one sum per workgroup |
| Workgroup | 64 x 1 x 1 | 64 x 1 x 1 |
| ISA | 120 bytes (30 dwords) | 432 bytes (108 dwords) |
| `COMPUTE_PGM_RSRC1` | `0x202C0001` | `0x002C0001` |
| `COMPUTE_PGM_RSRC2` | `0x0000008E` | `0x0001008A` |
| `COMPUTE_PGM_RSRC3` | `0x00000030` | `0x00000050` |
| USER_SGPR | 7 | 5 |
| SGPRs / VGPRs | 108 / 16 | 108 / 16 |
| LDS | 0 bytes | 256 bytes (RSRC2 field 2 = 1024-byte allocation) |
| `subgroupSize` | 32 | 32 |

Both were compiled with `RADV_PERFTEST=cswave32`, and both report
`subgroupSize == 32` from the driver itself. The reduce kernel's Wave32 shape is
also visible in its ISA: every mask operation is the 32-bit `exec_lo` form
(`s_andn2_b32`), with no `exec`/hi pair anywhere, and its LDS traffic is real
(`ds_write_b32` / `ds_read_b32`) because 64 threads span two waves.

### 5.3 The user-SGPR ABI

The push-constant block is lowered to `COMPUTE_USER_DATA_0..N` in declaration
order, low dword first. This was read off ACO's own disassembly of each kernel
(`@load_scalar_arg_amd base=N`), not inferred:

```
vecadd_u32      USER_DATA_0:1 = A (lo, hi)   USER_SGPR = 7
                USER_DATA_2:3 = B (lo, hi)
                USER_DATA_4:5 = C (lo, hi)
                USER_DATA_6   = count
                s[7]          = workgroup id X   (system SGPR, after the 7 user ones)

wave32_reduce   USER_DATA_0:1 = src (lo, hi) USER_SGPR = 5
                USER_DATA_2:3 = dst (lo, hi)
                USER_DATA_4   = count
                s[5]          = workgroup id X
```

`COMPUTE_PGM_RSRC2.USER_SGPR` is the count of user SGPRs the shader consumes,
and the encoder refuses a dispatch whose `n_user_data` does not equal it — a
short read would have the shader consume registers the CP never wrote.

### 5.4 The Stage 1C encoder

`nvmtl_pm4_emit_compute_dispatch_bda()` emits, in order:

1. the **hardware-proven preamble**, byte for byte — `ACQUIRE_MEM`,
   `COMPUTE_START_X/Y/Z`, `COMPUTE_TMPRING_SIZE`, `COMPUTE_SHADER_CHKSUM`,
   `DESTINATION_EN_SE0..3`, `COMPUTE_USER_ACCUM`, the two `REQ_CTRL` pairs.
   These 36 dwords are the proven clear's dwords 0..35 and the unit test asserts
   that equality, so the preamble cannot drift from what hardware ran;
2. `COMPUTE_PGM_LO/HI` in one `n=3` packet, as the proven clear writes them;
3. the compiler's own `COMPUTE_PGM_RSRC1/2/3` — not re-derived from a register
   count, because a kernel with more VGPRs or LDS needs a different word;
4. `COMPUTE_RESOURCE_LIMITS` and the kernel's real `COMPUTE_NUM_THREAD_X/Y/Z`;
5. `COMPUTE_USER_DATA_0..N`, the BDA push constants verbatim;
6. `DISPATCH_DIRECT` with `COMPUTE_SHADER_EN | CS_W32_EN` (`0x8001`) — and
   nothing else, because the preamble already programs `COMPUTE_START_X/Y/Z`
   so `FORCE_START_AT_000` is not needed;
7. the proven 2-dword `0xffff1000` tail.

The only initiator bit added over the proven clear is `CS_W32_EN`, which §0.1
establishes as the sole wave-size control on gfx11. Everything else is the
byte sequence that already retired 50 consecutive submissions on the 780M.

The encoder refuses, before writing a dword: a non-Wave32 shader, a wave64
NN/MPS shader, an unaligned ISA VA, an empty ISA, **an ISA whose last dword is
not `s_endpgm`** (the truncated/mis-parsed case), a zero dispatch dimension, a
zero threadgroup dimension, a user-data count over 16, and a user-data count
that disagrees with `RSRC2.USER_SGPR`.

### 5.5 The offline IB, dword by dword

`tools/native_compute_probe --mode vecadd --dry-run --dump-ib` (89 dwords,
356 bytes) and `--mode reduce` (83 dwords, 332 bytes) encode and walk both IBs
with the CP's packet rules, and return before the first IOKit call. The vecadd
IB for a 64-record dispatch at a representative arena:

| dwords | packet | contents |
| --- | --- | --- |
| 0..7 | `ACQUIRE_MEM` `0xC0065800` | invalidate I/Sc/V/L1/L2, write back L2, GCR `0xC381` |
| 8..12 | `SET_SH_REG` `0x204` | `COMPUTE_START_X/Y/Z` = 0 |
| 13..15 | `SET_SH_REG` `0x218` | `COMPUTE_TMPRING_SIZE` = 0 |
| 16..18 | `SET_SH_REG` `0x222` | `COMPUTE_SHADER_CHKSUM` = 0 |
| 19..23 | `SET_SH_REG` `0x224` | `DESTINATION_EN_SE0..3` = 0 |
| 24..26 | `SET_UCONFIG_REG` `0x22A` | `COMPUTE_USER_ACCUM` = 0 |
| 27..34 | two `0xC0029B02` | `REQ_CTRL` pairs, `0xFFFFFFFF` |
| 36..39 | `SET_SH_REG` `0x20C` | `PGM_LO = isa>>8`, `PGM_HI = isa>>40` |
| 40..48 | three `SET_SH_REG` | `RSRC1 0x202C0001`, `RSRC2 0x0000008E`, `RSRC3 0x00000030` |
| 49..60 | four `SET_SH_REG` | `RESOURCE_LIMITS 0`, `NUM_THREAD 64/1/1` |
| 61..81 | seven `SET_SH_REG` | `USER_DATA_0..6` = A lo/hi, B lo/hi, C lo/hi, count |
| 82..86 | `DISPATCH_DIRECT` `0xC0031502` | grid 1x1x1, initiator `0x8001` |
| 87..88 | `0xFFFF1000` x2 | the proven terminator pair |

The reduce IB is the same shape with five user-data words instead of seven and
the reduce kernel's RSRC/LDS values.

### 5.6 What Stage 1C does *not* do

- **No in-IB fence.** Like the proven clear, the Stage 1C IB ends without a
  `RELEASE_MEM`; the queue's own fence retires the submission.
- **No change to `kKextBuild`** (stays 36), to `PhxBringup`, or to any kext.
- **No driver path.** `NVMTLDriver` does not call the Stage 1C encoder; it is a
  standalone tool path, so no application can reach it.

---

### 5.7 Stage 1C live 780M evidence (2026-12-15)

#### 5.7.1 Conditions

- Radeon 780M (`gfx1103`), `PhxBringup` v2 build 36, ABI 1.12, VMID 8.
- The probe ran as **euid 501, unprivileged**, with no sudo.
- No kext, bundle, AuxKC, EFI, `NMTrustList.kext` or `NVMTLDriver.bundle` change.
  `kKextBuild` stayed 36 throughout.
- Five fault counters sampled before the run and after **every** submission;
  any movement aborts the run with exit 9 and nothing is retried.
- WindowServer PID sampled at the same points.

#### 5.7.2 Offline gates re-run first

Both dispatches passed the CP packet-walk gate before any submit:

| mode | IB | packets | `DISPATCH_DIRECT` | initiator |
| --- | --- | --- | --- | --- |
| `vecadd` | 89 dwords (356 B) | 25 | dword 82 | `0x8001` |
| `reduce` | 83 dwords (332 B) | 23 | dword 76 | `0x8001` |

The preamble of each was asserted equal to the 36 hardware-proven dwords.

#### 5.7.3 Results

| run | workload | result | faults | WindowServer |
| --- | --- | --- | --- | --- |
| `--mode vecadd --iters 1` | 4096 elements | **4096/4096 bit-exact** | 0 | unchanged (204) |
| `--mode reduce --iters 1` | 4096 elements → 64 workgroups | **64/64 sums bit-exact** | 0 | unchanged (204) |
| `--mode vecadd --iters 50` | 4096 elements | 4096/4096 bit-exact, 50/50 retired | 0 | unchanged (204) |
| `--mode reduce --iters 50` | 4096 elements → 64 workgroups | 64/64 sums bit-exact, 50/50 retired | 0 | unchanged (204) |
| `--mode clear --iters 5` (Stage 1B regression) | 64 records × 16 B | 256/256 dwords bit-exact | 0 | unchanged (204) |

The vecadd kernel computes `C[i] = A[i] + B[i]` with `A[i] = i` and
`B[i] = i * 3`, so every element is checked against `4i`. The reduction reads
`src` (staged at A) and sums each 64-element workgroup, so workgroup `g` is
checked against `4096g + 2016`; the first observed value, `0x000007E0` = 2016,
is exactly `sum(0..63)`.

#### 5.7.4 Native PM4 vs RADV Vulkan latency

The RADV side runs the **same** `vecadd_u32` kernel — the same GLSL, the same
SPIR-V (`src/nmplugin/nvmtl_gfx1103_vecadd_spv.h`), the same 4096-element
workload, the same 64×64 dispatch — through the same Mesa RADV build
(`RADV_PERFTEST=cswave32`), differing only in who built the command
stream: a hand-built PM4 IB on the compute ring versus a Vulkan command buffer.

Each figure is submit-to-fence over 50 submissions, measured with
`mach_absolute_time`, on an idle desktop. Eight interleaved rounds (native and
RADV alternating, so a thermal or load drift hits both):

| round | Native PM4 median | RADV median |
| --- | --- | --- |
| 1 | 0.123 ms | 0.108 ms |
| 2 | 0.123 ms | 0.107 ms |
| 3 | 0.105 ms | 0.104 ms |
| 4 | 0.114 ms | 0.116 ms |
| 5 | 0.123 ms | 0.127 ms |
| 6 | 0.111 ms | 0.116 ms |
| 7 | 0.123 ms | 0.128 ms |
| 8 | 0.118 ms | 0.105 ms |
| **median of medians** | **0.120 ms** | **0.112 ms** |

The reduction, native only: **median 0.123 ms**, min 0.092 ms, max 0.141 ms
over 50 submissions.

Read plainly: **the two paths are within about 7 % of each other and their
distributions overlap** — RADV was faster in four rounds, native in four. The
earlier three-round sample suggested a 15–25 % native deficit; eight rounds show
that was sampling noise, and the table above is the corrected record.

That is the expected shape. Both paths execute the same kernel on the same
ring, so they pay the same GPU time; the measured interval is dominated by
per-submit userspace and kernel bookkeeping, which for a workload this small is
noise-competitive. The native path rebuilds and submits one IB per iteration and
waits on its own sequence; RADV submits a pre-recorded command buffer through
its winsys. Neither difference is large enough to separate them at 4096
elements.

This stage's claim is correctness and ownership of the command stream, not a
performance win. The numbers are recorded so a later optimisation has a
baseline, and so a future regression is visible.

#### 5.7.5 Post-run state

All five fault counters read **0** after every run and after the whole session:

```
debug.phx_pm_errors=0  debug.phx_hang_kills=0  debug.phx_soft_resets=0
debug.phx_uma_vram_faults=0  debug.phxfb_zc_faults=0
```

WindowServer PID 204 before and after. `PhxBringup` still build 36, still
`kKextBuild` 36.

---

## 6. Stage 2 — the multi-dispatch single-IB batch engine, and the opt-in driver wiring

Status: **batch engine verified live on the 780M (2026-12-15).** The batch
engine, the inter-dispatch sync and the opt-in driver wiring were built and
gated offline in Phase 1; Phase 2 then ran the dependent chain on the 780M under
explicit owner approval (Option 1, Item 92), proving the
`EVENT_WRITE(CS_PARTIAL_FLUSH)` + `ACQUIRE_MEM` pair on silicon bit-for-bit
(§6.7). No kext, bundle, AuxKC, EFI or `NMTrustList.kext` is touched, and
`kKextBuild` stays at **36**.

Stage 1C emits one dispatch per IB. A dependent chain (`C = A + B`, then
`D = C + B`, or a reduction over `C`) would need one submit and one fence wait
per step. Stage 2 puts N dispatches in a **single IB** behind a **single
submit**:

```
[proven 36-dword preamble]                     emitted ONCE
dispatch 0        state + USER_DATA + DISPATCH_DIRECT
[EVENT_WRITE CS_PARTIAL_FLUSH][ACQUIRE_MEM]    when a barrier is requested
dispatch 1        ...
...
[0xffff1000 NOP pair]                          emitted ONCE, at the very end
```

### 6.1 The batch API

`src/nmplugin/nvmtl_pm4_compute.{h,c}`:

| Function | Contract |
| --- | --- |
| `nvmtl_pm4_batch_begin(b, dst, cap)` | Opens a batch and emits the proven 36-dword preamble once. A capacity that cannot hold the preamble is refused here. |
| `nvmtl_pm4_batch_append_dispatch_bda(b, d, need_barrier)` | Validates the dispatch with `nvmtl_pm4_stage1c_validate` (wave32, `s_endpgm`, 256-byte alignment, non-zero dims, USER_SGPR agreement) **before** writing a dword, then emits an optional barrier and the dispatch. A refusal leaves the batch exactly as it was. |
| `nvmtl_pm4_batch_end(b, out)` | Appends the proven tail, checks `out <= cap`, and runs the **mandatory** `nvmtl_pm4_validate_ib` gate over the whole IB. Any failure rolls the buffer back to its pre-`begin` state. |
| `nvmtl_pm4_batch_abort(b)` | Rolls an open batch back. Safe on an idle batch. |
| `nvmtl_pm4_batch_dispatch_dwords(d, barrier, skip_state)` | Sizing helper. Never writes. |

The per-dispatch body is the **same function** the Stage 1C emitter calls
(`batch_dispatch_body`), so the two encoders cannot drift: a Stage 1C dispatch
and a one-dispatch batch produce identical bytes, and the unit test asserts it.

**The `same_pipeline` fast path.** When `same_pipeline` is set *and* the
dispatch's pipeline identity (ISA VA, `RSRC1/2/3`, `RESOURCE_LIMITS`,
`NUM_THREAD_X/Y/Z`) equals the previous dispatch's, the encoder skips the
redundant `COMPUTE_PGM_*` and `RSRC*` writes. It **always** rewrites every
`COMPUTE_USER_DATA_*` word and the `DISPATCH_DIRECT`. The caller cannot silently
skip a state write for a *different* pipeline: the encoder checks the identity
itself, and a pipeline switch writes the full state regardless.

### 6.2 The inter-dispatch sync: `EVENT_WRITE` `CS_PARTIAL_FLUSH` + `ACQUIRE_MEM`

A dependent dispatch `k+1` must not read what dispatch `k` wrote until `k`'s
waves have retired **and** the write has left the GPU caches. On gfx11 that is
two packets, in the order Mesa's `ac_barrier.c` emits them for
`AC_BARRIER_SYNC_CS`: `ac_cmdbuf_event_write(V_028A90_CS_PARTIAL_FLUSH)`, then
`ac_emit_cp_acquire_mem`.

Every number below is read from Mesa, not guessed:

| Field | Value | Source |
| --- | --- | --- |
| `PKT3_EVENT_WRITE` opcode | `0x46` | `src/amd/common/sid.h`: `#define PKT3_EVENT_WRITE 0x46` |
| `EVENT_TYPE` shift / mask | `<< 0`, `0x3F` | `sid.h`: `EVENT_TYPE(x) ((x) << 0)` |
| `EVENT_INDEX` shift / mask | `<< 8`, `0x1F00` | `sid.h`: `EVENT_INDEX(x) ((x) << 8)` |
| `CS_PARTIAL_FLUSH` event type | `7` | `src/amd/registers/gfx11.json`, `VGT_EVENT_TYPE` |
| partial-flush `EVENT_INDEX` | `4` | `ac_cmdbuf.h`: `... == V_028A90_CS_PARTIAL_FLUSH ? 4 : ...` |

So the packet is two dwords — header `PKT3(0x46, 0) = 0xC0004600`, payload
`(7 << 0) | (4 << 8) = 0x0407` — followed by the proven 8-dword `ACQUIRE_MEM`
(`0xC0065800`, GCR `0xC381`) the working ring in `tools/phxctl/mesboot.c` uses.
The batch emits it only before a dispatch that is not the first, and only when
the caller asks: there is nothing before dispatch 0.

The unit tests assert the derivation (`0x0407`, `0xC0004600`) and decode the
emitted bytes back out, so a drift fails offline rather than on the ring that
drives the panel.

### 6.3 The CP packet-walk gate

`nvmtl_pm4_validate_ib(ib, dwords, &bad_at)` decodes a whole IB with the CP's
own packet rules and refuses anything that is not a well-formed type-3 stream
ending on the proven `0xffff1000` pair. It validates, structurally:

- every header is type 3 (any type 0/1/2 header mid-stream is a desync);
- every packet's declared count fits inside the IB;
- `DISPATCH_DIRECT` (0x15) carries exactly 4 payload dwords;
- `EVENT_WRITE` (0x46) carries exactly 1 payload dword, and it must be exactly
  the `CS_PARTIAL_FLUSH` word this file derives — any other event, index or
  stray bit is refused;
- `ACQUIRE_MEM` (0x58) carries exactly 7 payload dwords;
- the three register-write forms the proven preamble uses — `SET_SH_REG` (0x76),
  `SET_UCONFIG_REG` (0x79), `SET_SH_REG_INDEX` (0x9B) — carry at least their
  register-index dword;
- the IB ends on the two-dword `0xffff1000` terminator after at least one
  `DISPATCH_DIRECT`.

`nvmtl_pm4_batch_end` runs this gate over the **whole** multi-dispatch IB and
refuses to hand back a stream that fails it, so a malformed `EVENT_WRITE`, an
overflow, a missing terminator or a stray packet can never reach a caller — let
alone the hardware.

### 6.4 The opt-in dual-backend wiring in `NVMTLDriver`

The Stage 0 routing (`nvmtl_compute_backend.h`) is unchanged and the default
remains `radv`. Stage 2 Phase 1 adds three things, all offline:

1. **A per-command-buffer state machine** (`nvmtl_native_compute.{h,c}`). A
   compute command buffer routes to native only when **every** dispatch in it is
   eligible. The decision is sticky downward: a buffer that binds a texture, a
   sampler, an indirect dispatch or a render pass falls back to `radv` with the
   **first** counted reason, and a later eligible dispatch cannot resurrect it.
   `nvmtl_native_cb_finish` returns native only for a buffer that stayed
   eligible and recorded at least one dispatch.
2. **A pure-C `radv_shader_binary_legacy` decoder** (`nvmtl_radv_binary.{h,c}`).
   It is the same parser `tools/radv_isa_extract.py` is, with the same layout
   and the same strict refusals, so `NVMTLDriver` can read its own
   `VkPipelineCache` in-process without spawning Python. It refuses a
   non-AMD header, a non-legacy binary type, a blob with no `s_endpgm`, a size
   run that does not self-consistently locate the code, and — at the `extract`
   level — an ISA whose `RSRC1.VGPRS` field is not the **wave32** encoding of its
   VGPR count.
3. **A real readiness probe** (`nvmtl_vk.c`, `nvmtl_native_backend_probe`). Stage
   0 hard-coded `native_ready = 0`. Phase 1 replaces it with a probe that reads
   the process's `VkPipelineCache` and decodes it with the C decoder. It submits
   nothing, allocates nothing, and opens no device. **The routing is still
   unchanged:** even when native is selected and ready, `nvmtl_vk_cmd_dispatch`
   still ends at the existing RADV dispatch, because Phase 1 has no live native
   transport — the only transport is the offline mock. A "ready" answer means
   the encoder *could* run, not that it will; Phase 2 wires the submit.

`nvmtl_native_submit_batch` is the one function that would submit a batch. It
encodes, gates, submits and waits through a `nvmtl_pm4_transport` vtable. In
Phase 1 the only vtable any test supplies is the in-memory mock, so the whole
path — encode, gate, submit, fence, readback of the captured dwords — runs with
**zero** device access.

`nvmtl_vk_compute_backend_counts` exposes the routing counters so a live run can
prove which dispatches *would* have moved and why.

### 6.5 Offline verification (2026-12-15, Phase 1; still re-run in Phase 2)

| Check | Result |
| --- | --- |
| `tests/test_native_compute_backend` (ASan + UBSan) | **PASS — 1766 checks** |
| `native_compute_probe --mode batch-vecadd --dry-run` | exit 0, CP walk PASS, 64 dispatches, 63 barriers, **zero IOKit** |
| `radv_isa_extract.py --selftest` | OK (11 checks) |
| `make test-core` | OK (37 tests, ASan + UBSan) |
| `make test-security` | OK (26 tests) |
| `make check-native-compute-compile` | OK, 3 units, zero warnings |
| `make check-nmplugin-compile` | OK, `NVMTLDevice.m` + `nvmtl_vk.c` syntax only, no bundle written |

(In Phase 1, `--mode batch-vecadd` without `--dry-run` was refused with exit 2
because live execution was gated. Phase 2, under owner approval, removed that
gate: without `--dry-run` the probe now submits the chain on the compute queue
under the same abort discipline as Stage 1B/1C, §6.7.)

The batch dry run for 64 chained dispatches encodes **2357 dwords** (9428 bytes):
the 36-dword preamble once, 64 dispatch bodies, 63 inter-dispatch barriers, and
the 2-dword tail. The `--batch N` chain in `tools/native_compute_probe.cpp`
computes `C = A + B` then `C += B` 63 more times, so `C[i] == A[i] + 64*B[i]`;
that is the exact data-visibility property Phase 2 proved bit-for-bit (§6.7).

`tools/native_compute_radv_bench.cpp --batch 64` records the same dependent
chain — 64 `vkCmdDispatch` with a compute-to-compute memory barrier between each
— in **one** `VkCommandBuffer` and submits it in **one** `vkQueueSubmit`, so the
Phase 2 comparison is apples-to-apples.

### 6.6 What Stage 2 Phase 1 did *not* do (now closed by Phase 2, §6.7)

- ~~**No hardware submit.**~~ Phase 2 ran the batch engine on the 780M (§6.7):
  the inter-dispatch `EVENT_WRITE` + `ACQUIRE_MEM` pair is now **proven on
  silicon**, bit-for-bit, with zero fault counters moving.
- **No change to the default `radv` path.** With `NVMTL_COMPUTE_BACKEND` unset,
  or set to anything but `native`, routing returns `radv` and the existing code
  runs unchanged. `WindowServer` and the render/video processes are pinned to
  `radv` before the environment is read. (Still true.)
- **No live native ops table in the driver.** `nvmtl_native_submit_batch` exists
  and is unit-tested against the mock, but `nvmtl_vk_cmd_dispatch` does not call
  it. The live submit in Phase 2 is the standalone `native_compute_probe` leaf
  binary (§6.7), not a driver path. (Still true.)
- **No change to `kKextBuild`** (stays 36), `PhxBringup`, `PhxAccel` or
  `SMCPhxSensor`. (Still true.)

---

## 6.7 Stage 2 Phase 2 live 780M evidence (2026-12-15)

Owner-approved Option 1 on Item 92. The batch engine was run live on the
Radeon 780M, unprivileged, through the same standalone `native_compute_probe`
leaf binary Stage 1B/1C use. No kext, bundle, AuxKC, EFI, `NMTrustList.kext` or
`NVMTLDriver.bundle` change; `kKextBuild` stayed 36 throughout.

### 6.7.1 Conditions

| | |
| --- | --- |
| GPU | Radeon 780M (`gfx1103`), `PhxBringup` v2 build 36, ABI 1.12, VMID 8 |
| Privilege | euid **501** (unprivileged; no sudo) |
| Chain | `--mode batch-vecadd --batch N`: `C = A + B`, then `C += B` (N-1) more times, so `C[i] == A[i] + N*B[i]` |
| Data | 4096 uint32 elements, `A[i] = i`, `B[i] = i*3` |
| Gate | `nvmtl_pm4_validate_ib` (CP packet walk) re-run on the live bytes before every submit |
| Abort | five `debug.phx*` counters + WindowServer PID sampled before the run and after **every** submission; any movement stops with exit 9, nothing retried |

### 6.7.2 Safety step-up: `--batch 2` first (one sync pair on silicon)

The smallest chain that exercises exactly **one** inter-dispatch
`EVENT_WRITE(CS_PARTIAL_FLUSH)` + `ACQUIRE_MEM` pair, run before the full chain:

```
batch-vecadd: encoded 125 dwords (500 bytes) for 2 chained dispatches
batch-vecadd: gate PASS - 125 dwords, 2 dispatches, 1 inter-dispatch barriers
batch-vecadd: readback 4096/4096 elements match (C[i] == A[i] + 2*B[i]), 0 mismatches
after : WindowServer=204 phx_pm_errors=0 phx_hang_kills=0 phx_soft_resets=0 phx_uma_vram_faults=0 phxfb_zc_faults=0
RESULT: PASS - batch-vecadd, 2 dispatches (C = A + 2*B), 4096/4096 bit-exact, 0 faults, WindowServer unchanged
```

This is the direct proof that the inter-dispatch sync makes dispatch 1 observe
dispatch 0's stores: without the `EVENT_WRITE` + `ACQUIRE_MEM` pair, dispatch 1
would read the poison or a stale `C`, and the readback would fail. It is
bit-exact, so the pair works on gfx1103.

### 6.7.3 Full 64-dispatch dependent chain (50 submissions)

```
batch-vecadd: encoded 2357 dwords (9428 bytes) for 64 chained dispatches
batch-vecadd: gate PASS - 2357 dwords, 64 dispatches, 63 inter-dispatch barriers
batch-vecadd: readback 4096/4096 elements match (C[i] == A[i] + 64*B[i]), 0 mismatches
batch-vecadd: latency 50/50 submissions, median 0.277 ms, min 0.225 ms, max 0.319 ms (4.332 us/dispatch)
after : WindowServer=204 phx_pm_errors=0 phx_hang_kills=0 phx_soft_resets=0 phx_uma_vram_faults=0 phxfb_zc_faults=0
RESULT: PASS - batch-vecadd, 64 dispatches (C = A + 64*B), 4096/4096 bit-exact, 50 submissions, median 0.277 ms (4.332 us/dispatch), 0 faults, WindowServer unchanged
```

**4096/4096 elements bit-exact across all 64 chained dispatches, 50/50
submissions retired, zero fault counters moved, WindowServer PID 204
unchanged.** One 2357-dword IB, one submit per iteration.

### 6.7.4 Native PM4 vs RADV Vulkan, 64-dispatch single-submit (interleaved, 8 rounds)

Both paths run the **same** `vecadd_u32` kernel on the **same** dependent chain
(`C += B` 64 times, one compute-to-compute barrier between each step), in **one**
submit: the native path submits one 2357-dword PM4 IB; RADV records 64
`vkCmdDispatch` with a memory barrier between each in one `VkCommandBuffer` and
submits it in one `vkQueueSubmit`. Each figure is the median submit-to-fence over
50 submissions. The two paths alternate each round, so any thermal or load drift
hits both.

| round | Native PM4 median | RADV median |
| --- | --- | --- |
| 1 | 0.237 ms | 0.230 ms |
| 2 | 0.291 ms | 0.198 ms |
| 3 | 0.287 ms | 0.283 ms |
| 4 | 0.280 ms | 0.218 ms |
| 5 | 0.289 ms | 0.260 ms |
| 6 | 0.290 ms | 0.287 ms |
| 7 | 0.280 ms | 0.283 ms |
| 8 | 0.287 ms | 0.270 ms |
| **median of medians** | **0.287 ms** | **0.265 ms** |
| **per-dispatch amortized** | **4.484 µs** | **4.141 µs** |

All 8 rounds completed with the five fault counters at 0 and WindowServer PID
204 unchanged after **every** native and every RADV round.

Read plainly: at 64 dispatches in one submit the two paths are within about
**8 %** of each other (0.287 ms vs 0.265 ms), and RADV was the faster path in 7
of the 8 rounds (native won round 7 by 0.003 ms). The gap is small and both
paths' spreads overlap — native's slowest round (0.291 ms) is only 0.004 ms
above RADV's slowest (0.287 ms) — but the direction is consistent here: RADV
is a little ahead. Both execute the same kernel on the same ring and pay the
same GPU time; the interval is dominated by per-submit bookkeeping, where RADV's
pre-recorded command buffer and winsys submit edge out the native path's
per-iteration IB rebuild and its own sequence wait.

The batching itself is the win: the same chain took ~4.3–4.5 µs per dispatch in
one submit versus the ~0.11 ms per **single** dispatch Stage 1C measured (a
single-dispatch submit-to-fence was ~0.12 ms, so 64 separate submits would be
~7.7 ms; the batched chain is ~0.28 ms). That ~27× reduction in submit-to-fence
for a 64-step chain is what the single-IB batch engine buys, and it is the same
on both paths because both now submit once.

### 6.7.5 Stage 1B/1C regression after the batch runs

Re-run on the same session, after the batch work, to prove the batch path did
not disturb the proven paths:

| mode | result | faults |
| --- | --- | --- |
| `clear --iters 5` | 256/256 dwords bit-exact | 0 |
| `vecadd --iters 5` | 4096/4096 elements bit-exact | 0 |
| `reduce --iters 5` | 64/64 workgroup sums bit-exact | 0 |

### 6.7.6 Post-run state

```
debug.phx_pm_errors=0  debug.phx_hang_kills=0  debug.phx_soft_resets=0
debug.phx_uma_vram_faults=0  debug.phxfb_zc_faults=0
```

WindowServer PID 204 before and after. `PhxBringup` still build 36, still
`kKextBuild` 36. The batch probe is a leaf process: it allocates one 128 KiB GTT
BO, submits, reads back and frees the BO; no kext, bundle or AuxKC entry is
modified.

---

## 7. Stage 2B — VMID-safe runtime submission (offline)

Status: **Stage 2B Phase 1 offline complete.** The runtime that turns one eligible
compute command buffer into one VMID-B IB exists, is unit-tested against the mock
transport under ASan + UBSan, and is wired into `NVMTLDriver` for recording — but
**it submits nothing live**. The default path is still `radv`, unchanged. No kext,
bundle, AuxKC, EFI, NVRAM or SIP was touched, `kKextBuild` stayed 36, and no GPU
work was dispatched. Every build and test ran under `taskpolicy -b nice -n 15 … -j2`.

### 7.1 The hazard this section exists to prevent

Two clients hold a `PhxBringup` IOUserClient connection in one process:

| | client | GPUVM |
| --- | --- | --- |
| VMID A | `libvulkan_radeon.dylib` (RADV) | `vkGetBufferDeviceAddress` returns addresses here |
| VMID B | `NVMTLDriver`'s `PhxNativeABI` transport | the native path's own BOs live here |

A GPUVA is virtual **in one GPUVM**. Handing a VMID A address to a VMID B
submission is not a translation problem — the address is simply unmapped in B, and
the CP faults the whole channel. So the native path treats every RADV address as
**poison**, never as something to convert.

### 7.2 The contract (`nvmtl_native_vmid.h`)

Three rules, all enforced in code, all unit-tested:

1. **A native dispatch may name only VMID B addresses.** Every 64-bit BDA word the
   encoder splits from a pointer is checked against the arena (must be inside a live
   VMID B allocation) and the poison set (must not be a registered VMID A range).
   Poison is checked **first**, so a VMID A address that happens to fall inside the
   reported VMID B window is still refused.
2. **Data crosses by copy, never by aliasing.** A `MTLResourceStorageModeShared`
   buffer has a CPU map (`nvk_buffer.map`). The runtime copies its bytes into a
   host-mapped VMID B staging BO before the IB and back after the fence, so both the
   CPU view and any later RADV pass see the same bytes — exactly the coherency Metal
   promises for a Shared buffer.
3. **The emitted IB is scanned, not trusted.** After encoding, every dword is tested
   as a low half and every adjacent pair as a 64-bit little-endian address against
   the poison set (`nvmtl_native_ib_scan_poison`). A hit is a refusal with the
   `VMID_LEAK` reason, never a submit. The scan is deliberately conservative: a
   scalar that happens to equal a poison low half is a false positive, and a false
   positive is a fallback, not a fault.

The commit order (`nvmtl_native_runtime.c`) is: validate every dispatch → address
gate every BDA word → stage inputs → encode → CP packet walk + poison scan → one
submit → one fence wait → drain outputs. A refusal at any pre-submit step submits
**nothing**, so the caller can fall back to radv with no cleanup.

### 7.3 Why Option 1 (staged shadow BOs), not Option 2 (native-backed shared BOs)

The brief offered two shapes. Stage 2B implements **Option 1** and documents why
Option 2 is not the clean first step:

- `nvmtl_vk_buffer_import_host` imports **host pages** into RADV via
  `VK_EXT_external_memory_host`. It requires the pointer **and size** to be
  multiples of `nvmtl_vk_host_import_align()`; a `PhxNativeABI` BO's
  `IOConnectMapMemory64` mapping is page-aligned, so the import itself would work.
  But the imported memory still lives in **VMID A**: RADV binds it into a
  `VkBuffer` whose device address is a VMID A address, and every descriptor, the
  bindless heap and the address-table page that reference it are VMID A objects.
  Zero-copy would therefore make the *same pages* visible to both VMs, which is
  exactly what the isolation rule forbids reasoning about — and it does nothing for
  the address-table problem below.
- Option 1's cost is two `memcpy`s per staged buffer per submit. For the Stage 2B
  target (a few KB to a few hundred KB of shared parameters per dispatch chain)
  that is noise next to one IB submission and one fence wait, and it is provably
  VMID-safe because no VMID A address is ever named in the IB.

Option 2 stays a possible optimisation for Phase 3, gated on a separate review of
whether RADV's VMID A objects can reference VMID B pages at all.

### 7.4 The `metal2vulkan` compute ABI gap (`nvmtl_native_abi.h`)

There are two ways a compute kernel can be handed its buffers, and the native PM4
path implements exactly one:

| | shape | how ACO lowers it | native? |
| --- | --- | --- | --- |
| **(A)** push-constant BDA | `layout(push_constant) uniform { Buf A; Buf B; Buf C; uint count; }`, `Buf` a `GL_EXT_buffer_reference` | `COMPUTE_USER_DATA_0..N`: one 64-bit BDA per buffer, low dword first, then the scalar | **yes** |
| **(B)** descriptor sets | Metal `[[buffer(N)]]` → `DescriptorSet 0 / Binding N` in the driver's fixed layout; `array_ref` reads the address table at **Binding 640**; bindless in **set 2** | a `VkDescriptorSet` the driver writes, whose addresses come from `nvmtl_vk_buffer_address()` | **no** |

The gap is real and total. A `metal2vulkan` kernel of shape (B) would read a
descriptor set and an address table that are **RADV objects in VMID A**; the
dispatch push-constant block at offset 0 is 48 bytes of *grid parameters*
(`threads[3]`, `thread_base[3]`, `group_base[3]`, `groups[3]`), **not** buffer
addresses. Supplying those from VMID B is not a byte copy — it is re-implementing
RADV's descriptor layout and heap inside the native path.

So shape (B) is a hard fallback, and `nvmtl_native_abi.h` classifies it **by name**
before a single dword is emitted:

- `nvmtl_native_facts_from_spirv()` reads the module directly: the PushConstant
  variable and its struct members (64-bit `PhysicalStorageBuffer` pointers, 32-bit
  scalars, anything else), `PhysicalStorageBufferAddresses`, and every
  `DescriptorSet`/`Binding` decoration classified into the driver's own bands.
- `nvmtl_native_abi_classify()` names the shape: `ADDRESS_TABLE` (binding 640) and
  `BINDLESS_HEAP` (set 2) are reported before the plain `DESCRIPTOR_BUFFERS`
  diagnosis, because they are the more specific cause.
- `nvmtl_native_abi_eligible()` gates on, in order: wave32; the push-constant BDA
  shape; no textures or samplers; LDS ≤ 64 KiB; `USER_SGPR` equal to the block's
  word count; ISA 256-byte aligned.

The classifier is checked against the real `vecadd_u32` module in the test suite:
three BDA members plus one scalar, `USER_SGPR` 7, no descriptor bindings — shape
(A), eligible. Every shape (B) variant is asserted to classify by name and fall
back.

### 7.5 The driver wiring (`nvmtl_vk.c`)

- **Pipeline creation** classifies the module once (`nvmtl_native_facts_from_spirv`)
  and stores four facts on `nvk_pipeline`: the BDA user-data word count, the texture
  count, the other-binding count, and the ISA's native arena address (0 until
  placed). The `VkPipeline` is built exactly as before, so a fallback is instant.
- **`nvmtl_vk_cmd_dispatch`** feeds those facts to the per-command-buffer state
  machine (now `static inline` in `nvmtl_native_compute.h`, so the bundle needs no
  link dependency on the encoder). A command buffer with any ineligible op latches
  to radv with the first reason counted.
- **Submit is not wired.** Stage 2B Phase 1 records; it does not submit. The live
  transport is Phase 2. With `NVMTL_COMPUTE_BACKEND` unset, zero `PhxNativeABI`
  connections are opened, zero native BOs are allocated, and the existing path is
  byte-for-byte unchanged.

### 7.6 Offline verification (2026-12-15, Phase 1)

| Check | Result |
| --- | --- |
| `tests/test_native_compute_backend` (ASan + UBSan) | **PASS — 1979 checks**, 0 leaks |
| `make test-core` | OK (37 tests, ASan + UBSan) |
| `make test-security` | OK (26 tests) |
| `make check-native-compute-compile` | OK, 4 units, zero warnings |
| `make check-nmplugin-compile` | OK, `NVMTLDevice.m` + `nvmtl_vk.c` syntax only, no bundle written |
| `tests/test_build34_dcn_render_write.py` | OK (8 tests, 2 skipped); DCN anchors re-verified, digests re-pinned |

The Stage 2B suite proves, against the mock:

- **64 chained dispatches over three buffers** whose VMID A and VMID B addresses are
  deliberately unrelated → **one** submit, CP walk PASS, **zero** VMID A addresses
  in the IB, output coherent on the CPU map, `native_submits == 1`.
- A VMID A address in a BDA → refused with `VMID_LEAK`, **nothing submitted**.
- A foreign (neither VMID) address → refused the same way.
- A wave64 dispatch → refused **before** any staging copy or submit.
- Transport submit/wait failure → `TRANSPORT`, never a retired submit.
- An unopened runtime and a partial transport vtable → fail closed.
- Default env and `WindowServer` with `NVMTL_COMPUTE_BACKEND=native` → the runtime is
  never opened; the command buffer opens into FALLBACK and accumulates nothing.
- Mixed eligible + ineligible buffer (texture, indirect, non-buffer binding) → whole
  buffer to radv, first reason counted, native count 0.

### 7.7 Stage 2B Phase 2 live plan (needs explicit owner approval)

Nothing below runs without the owner's go-ahead and the hardware safety gate.

1. **Staged bundle first.** Build `NVMTLDriver.new` from this branch, sign, and
   validate in a staged copy — never an in-place write to the live bundle (§ live
   plugin replacement rules in `AGENTS.md`). Keep the old bundle for rollback.
2. **Leaf-process probe before any Metal app.** Extend `native_compute_probe` to run
   the runtime commit path against the live `PhxNativeABI` transport for the
   `vecadd_u32` kernel, proving the staged-copy round trip on real VMID B BOs with
   one submit and one fence, and zero fault counters moving.
3. **One Metal app, one dispatch chain.** A minimal Metal compute harness with
   `NVMTL_COMPUTE_BACKEND=native` and the Wave32 interlock scoped to that exact
   process name, comparing bit-exact output against the same run on `radv`.
4. **Only then** the runtime commit at submit, behind the opt-in env, with the
   fallback counters visible. WindowServer, graphics, video, RT, textures, samplers,
   indirect dispatch and Wave64 stay hard-pinned to `radv` throughout.

The staged-copy coherency rule is what makes step 3 safe to attempt at all: even if
the native path is wrong, the only way it can be wrong is a wrong *number*, never a
GPUVM fault, because no VMID A address can reach the IB.

---

## 8. Stage 2C — the Set-0 descriptor ABI, the BO pool and zero-copy (live on the 780M)

Status: **Stage 2C complete and verified on the 780M.** The native path now serves
the argument shape `metal2vulkan` actually emits, and it does so with zero-copy
shared buffers and a BO reuse pool. Everything below was measured on the live
780M under `euid=501` with no change to any bundle, kext, AuxKC, EFI or NVRAM.

### 8.1 What was in the way

Stage 1C/2 served shape **(A)**: three 64-bit buffer device addresses in the
push-constant block, which ACO lowers to `COMPUTE_USER_DATA_0..6`. A translated
Metal kernel has shape **(B)**: `[[buffer(N)]]` becomes
`layout(set = 0, binding = N)` storage buffers, and the shader loads its buffers
out of a *descriptor table* whose address arrives in user data.

Stage 2B's classifier already named shape (B) and routed it to radv. Stage 2C
makes it encodable.

### 8.2 The descriptor-set ABI, read out of the compiler

The decisive fact came from compiling the kernel with the project's own live
RADV/ACO and reading the result, not from a remembered enum. For
`vecadd_set0_u32`:

| evidence | value |
|---|---|
| `radv_userdata_locations.descriptor_sets[0]` (blob `+0x70`) | `sgpr_idx 0`, **`num_sgprs 1`** |
| `COMPUTE_PGM_RSRC2.USER_SGPR` | 2 (one set pointer + one scalar) |
| ISA dword 5 | `0xB0018000` = `s_movk_i32 s1, 0x8000` |
| ACO IR | `p_create_vector %21:s[0], 0xffff8000` |
| the two table loads | `s_load_dwordx8 s[8-15], s[0-1], 0` and `s_load_dwordx4 s[0-3], s[0-1], 32` |

`num_sgprs == 1` is the load-bearing number. RADV passes the descriptor set's
address as **32 bits** and the shader rebuilds the high half itself, so the address
it actually reads is

```
0xFFFF8000_<user_data_0>
```

and binding *N*'s descriptor sits at byte offset `N * 16` in that table. This is
recorded in `nvmtl_native_vmid.h` (`NVMTL_NATIVE_DESC_PTR_HIGH`) and enforced by
`nvmtl_pm4_write_set0_table`, which refuses a table outside that window for a
32-bit-pointer shader. A shader that declares `num_sgprs == 2` gets a full 64-bit
pointer and may live anywhere in the arena; the encoder checks which shape the
header declares.

### 8.3 The GFX11 storage-buffer descriptor

Four dwords, no descriptor cache, no hardware set layout — the 16 bytes *are* the
descriptor. The builder emits, for a 32-bit-element buffer:

| word | contents |
|---|---|
| `WORD0` | `BASE_LO` — address bits 31..0 |
| `WORD1` | `BASE_HI` (bits 47..32) \| `STRIDE << 16` (in bytes) |
| `WORD2` | `NUM_RECORDS` — the length in **elements** |
| `WORD3` | `DST_SEL` (bits 0..11) \| `FORMAT` (bits 12..18) \| `OOB` (bits 28..29) |

`WORD3` is pinned to the V# the constant-fill clear has carried on this 780M since
Stage 1B: **`0x1003DFAC`**, which decodes to `DST_SEL 4,5,6,7`, `FORMAT 61`, and the
OOB field `1`. The three constants compose that word, and a compile-time assert in
`nvmtl_pm4_compute.c` fails the build if a field shift ever drifts. The same layout
was confirmed against `_ac_set_buf_desc_word3` in the live
`libvulkan_radeon.dylib` (`shll $0xc` then `andl $0x3f` for FORMAT; `shll $0x15`
then `andl $0x30000000` for the OOB field).

**Address masking.** The descriptor carries 48 bits, and the kernel stores mappings
as `va_address & phx::vm::kVaMask`. The builder masks identically rather than
refusing a high-canonical address, so `0xFFFF8000_01234000` becomes `0x8000_01234000`
in `BASE_LO/HI` — the address the hardware walker will actually translate.

### 8.4 The BO reuse pool

`nvmtl_native_bo_pool` buckets a request by the next power of two at or above its
size (4 KiB … 1 MiB), caches released BOs per bucket, and is bounded at 32 BOs per
bucket. A release into a full bucket frees instead of growing, so a burst cannot pin
memory. Teardown drains every bucket exactly once, which the ASan run verifies.

**One table slot per dispatch.** The first live 64-dispatch run shared one table
across all 64 dispatches and produced `C = A + B` instead of `C = A + 64·B`: every
step bound step 0's `A`. The fix is that the table BO holds one 64-byte table per
dispatch (256 slots), and dispatch *k* names slot *k*. `test_set0_batch_distinct_tables`
pins this.

### 8.5 Zero-copy shared buffers

`nvmtl_native_stage.is_native_backed` marks a buffer that is *already* VMID B memory
(the Metal layer allocated it through the native transport). Binding it registers the
address in the arena so the gate admits it, runs **no** staging copy in either
direction, and never frees the BO — the caller owns it. The arena carries an
`owned` flag so teardown frees only what the runtime allocated.

### 8.6 Live 780M results (`euid=501`, zero live-system changes)

Baseline before the runs, and after every submission: all five fault counters `0`,
`WindowServer` PID `204`.

| run | result |
|---|---|
| `--mode set0-vecadd --iters 50` | **4096/4096 bit-exact**, 50/50 retired, median **0.117 ms** (116.5 µs/dispatch), 0 faults |
| `--mode set0-batch-vecadd --batch 64 --iters 50` | **4096/4096 bit-exact** (`C = A + 64·B`), 50/50 retired, median **0.402 ms** (**6.289 µs/dispatch**), 0 faults |
| `--mode clear` (Stage 1B) | 256/256 dwords, 20/20, 0 faults |
| `--mode vecadd` (Stage 1C) | 4096/4096, 50/50, 0 faults |
| `--mode reduce` (Stage 1C) | 64/64, 50/50, 0 faults |
| `--mode batch-vecadd --batch 64` (Stage 2) | 4096/4096, 50/50, 4.511 µs/dispatch, 0 faults |

Offline: `test_native_compute_backend` **2282 checks** under ASan+UBSan, zero leaks;
`make test-core` 37 tests; `make test-security` 26 tests; the four compile gates and
`radv_isa_extract --selftest` all pass.

### 8.7 What Stage 2C does not claim

The Set-0 path serves **storage buffers only**. A module with an image, sampler,
set-2 bindless heap or the binding-640 address table is still refused by the Stage 2B
classifier and routed to radv, and the native path still never serves WindowServer,
graphics, video or a Wave64 NN/MPS kernel. The live runs above drive the probe's own
BOs; wiring the runtime into the driver's submit path is still behind
`NVMTL_COMPUTE_BACKEND=native` and the staged-bundle procedure in §7.7.

---

## 9. Stage 2D — async multi-CB pipeline, pure-C transport, MPS-shaped kernels and the opt-in driver commit (Phase 1)

Status: **Stage 2D Phase 1 complete: offline, staged-build and live-780M verified.** All live work ran
unprivileged (`euid=501`, no sudo) through standalone probe/bench tools; no bundle, kext, AuxKC, EFI, NVRAM, SIP,
AMFI or WindowServer state was changed, `kKextBuild` stayed **36**, `PhxBringup` build 36, and every run sampled the
five `debug.phx*` counters and the WindowServer PID before the run and after every submission (0 faults, PID 204
throughout). The new `NVMTLDriver` wiring is built, signed and checked only as a **staged** `NVMTLDriver.new`
(`build/nmplugin_stage/`); it is not installed.

### 9.1 The `metal2vulkan` Set-0 ABI audit (what the driver actually emits)

The translator was run read-only on cached AIR kernels (`add_seven`, `update_visible_count`) and the resulting
SPIR-V was disassembled. The facts the native path needs are not assumptions:

| Fact | Evidence (live `libnvmtl_translate.dylib`, 2.4.1) |
| --- | --- |
| Push-constant block | `metal2vulkan_dispatch_region`: an `OpTypeStruct` of **12 uint32** members at offsets 0..44 = `threads[3]`, `thread_base[3]`, `group_base[3]`, `groups[3]` (48 bytes) |
| `[[buffer(N)]]` arguments | `OpVariable` `StorageBuffer` at `DescriptorSet 0`, `Binding N`; the driver's set-0 layout places N in 0..31 |
| `constant` args / `setBytes` | also Set-0 `StorageBuffer` bindings (the driver binds a ring buffer); there is no uniform-buffer binding |
| Grid read by the kernel | a kernel using `thread_position_in_grid` emits `gl_GlobalInvocationID + pc.thread_base` (member 3, offset 12); it references only the members it reads |
| Address table / bindless | only when the kernel uses `array_ref` → `Binding 640`, or set 2; pure storage-buffer kernels do not |
| Descriptor-set user data | `radv_userdata_locations.descriptor_sets[0]` at blob `+0x70` = `{sgpr_idx 0, num_sgprs 1}` → **32-bit** set pointer, high half `0xFFFF8000` materialised by `s_movk_i32` |
| Push-constant packing | `radv_userdata_locations.push_constant` at blob `+0xb8` = `{sgpr_idx 1, num_sgprs K}`. RADV packs **only the used members**, in ascending member order, into user SGPRs after the set pointer. `USER_SGPR = set0_num_sgprs + K` |

Verified examples: `add_seven` (reads member 3) → `USER_SGPR 2`; a kernel reading five members of the 48-byte
block → `USER_SGPR 6` (`set0 1 + pc 5`); the Stage 2D kernels below match the same rule (`matmul_f32`/`conv2d_f32`
use members 3 and 4 → `USER_SGPR 3`; `reduce_f32` uses member 3 → `USER_SGPR 2`).

`nvmtl_native_abi.h` now classifies this shape as **`NVMTL_NATIVE_ABI_SET0_STORAGE`** (distinct from
`DESCRIPTOR_BUFFERS`, `ADDRESS_TABLE`, `BINDLESS_HEAP` and `NONE`), records which push-constant members the
module reads (`pc_scalar_mask`/`pc_scalar_used`), and gates eligibility on Wave32 + `set0_ptr_sgprs ∈ {1,2}` +
`set0_user_sgpr == 0` + `USER_SGPR == set0_ptr_sgprs + pc_scalar_used` + LDS ≤ 64 KiB + 256-byte-aligned ISA.
Textures, samplers, uniform buffers, binding 640, set 2 and Wave64 are refused by name. `nvmtl_radv_binary`
decodes the two userdata-location entries from the shader binary header (offsets `0x70` / `0xb8`) and refuses
Set-0 when the header is too short to prove them. `nvmtl_pm4_set0_table` carries an `n_scalars[]` array so the
multi-word push-constant block is emitted as `USER_DATA_0 = table low half`, `USER_DATA_1..K = packed used words`.

### 9.2 Pure-C `PhxNativeABI` transport (`nvmtl_pm4_phxn_c.{h,c}`)

Pure C11 + IOKit (no C++), usable from `NVMTLDriver` and standalone tools. One `pthread_mutex_t` protects the
connection and a **1024-slot BO table with a reusable free list** (the old C++ header had 16 monotonic entries).
`nvmtl_phxn_c_bo_alloc(..., high)` places BOs in the kernel-reported low window or high window
(`0xFFFF8000_xxxxxxxx`) by bump cursor inside the `PHXN_SEL_QUERYINFO` ranges; `nvmtl_phxn_c_bo_cpu_map` returns
the `IOConnectMapMemory64` mapping; `nvmtl_phxn_c_bo_free` tears down in the hardware-proven order
`IOConnectUnmapMemory64 → PHX_AMDGPU_VA_OP_UNMAP → PHXN_SEL_BOFREE`; `nvmtl_phxn_c_submit` returns the seqno
without blocking; `nvmtl_phxn_c_wait_seq` takes a timeout (`0` = non-blocking poll) and is called **outside** the
state lock so a retirement wait never stalls a submit.

Audit note fixed here: the kernel's `PHXN_SEL_WAITSEQ` returns `{busy, retired, emitted}` — the third word is
`emitted_`, **not** the target sequence. The old C++ probe compared `out[2] == seqno`, which is false whenever a
newer submission is in flight. The pure-C transport decides retirement from `busy == 0 && retired >= seqno`,
which makes multi-in-flight waiting correct.

### 9.3 Async multi-CB runtime (`nvmtl_native_async.{h,c}`)

Transport-agnostic (the same code runs against the host-backed mock in ASan/UBSan tests and against
`nvmtl_pm4_phxn_c` live):

- **Ring of 16 slots.** Each slot owns a 64 KiB IB BO (low window), a lazy Set-0 table BO in the high window
  (256 table slots × 512-byte stride — the stride is sized for the driver's full 32-binding band, not the 3
  bindings of Stage 2C), and per-submission staged/zero-copy bindings from a bounded 4 KiB..1 MiB BO reuse pool.
- **`nvmtl_native_async_submit` is non-blocking.** It pre-validates every dispatch (Wave32, `s_endpgm`, alignment,
  USER_SGPR), gates the ISA, every table slot and every bound buffer against the VMID B arena and VMID A poison
  set, stages inputs or binds caller-owned zero-copy BOs, writes each Set-0 table into its own slot, encodes one IB,
  runs `nvmtl_pm4_validate_ib` plus the whole-IB poison scan, calls `submit_ib` once and enqueues the slot. It
  **never calls `wait_seq`**. Validation/gate/encode refusal submits nothing, rolls back every acquired BO and
  consumes no slot.
- **FIFO retirement thread.** Started by `open()`. Every retirer (background thread, `poll`, `wait`, `drain_all`,
  `close`) is serialized by a retire lock and advances the oldest slot only: `wait_seq` → drain staged outputs →
  raise the slot's `nvmtl_native_event` → invoke `on_complete` (strict FIFO) → recycle pooled BOs and the slot.
- **Events.** `nvmtl_native_event` is a monotonic `uint64_t` counter with a condvar wait (`init/destroy/signal/wait/
  value`), matching `MTLEvent`/`MTLSharedEvent`. A submit with an unsatisfied `wait_event` + `wait_value` is encoded
  and queued as deferred (returns seqno 0); the retirement thread submits deferred slots in FIFO order once the
  event reaches the value, and re-stages their staged inputs at that point so a command buffer that depends on an
  earlier CB's drained output observes it. `signal_event` is raised after retirement and before its callback.
- **Backpressure.** A submit into a full ring waits on `cond_progress` for the oldest slot to retire rather than
  failing. Callbacks run on the retirement thread and must not block on a full ring; a re-entrant submit from a
  full-ring callback is refused (`NVMTL_PM4_ERR_STATE`) instead of deadlocking.
- **Shutdown.** `close()` joins the thread, completes/cancels anything left, frees every BO (slot IB/table, shader
  BOs, pool) and destroys the mutex/condvars. Tests assert the mock has zero live BOs after close.

### 9.4 Three Wave32 MPS/CoreML-shaped kernels

Compiled with the live RADV/ACO compiler (`radv_isa_extract` with `--set0-storage-buffers N
--push-constant-bytes 48`, `subgroupSize 32`; generated ISA and SPIR-V headers are checked in and a re-run of
`make native-compute-kernels-extract-stage2d` is byte-identical):

| kernel | shape | Set-0 bindings | tg / grid | USER_SGPR | LDS | ISA |
| --- | --- | --- | --- | --- | --- | --- |
| `matmul_f32` | 128×128 fp32 `C=A*B`, 16×16 workgroup, LDS tiling + `barrier()` | 0=A 1=B 2=C | 16×16×1 / 8×8×1 | 3 (set0 + `thread_base.x/y`) | 2048 B | 646 dwords |
| `conv2d_f32` | 3×3 NCHW conv, C_in=16 C_out=16 H=32 W=32, pad=1, stride=1, bias+ReLU | 0=in 1=w 2=bias 3=out | 8×8×1 / 4×4×16 | 3 | 0 B | 322 dwords |
| `reduce_f32` | 65536 fp32 sum+max → 256 partials, 64-thread LDS tree reduction | 0=src 1=sums 2=maxs | 64×1×1 / 256×1×1 | 2 (set0 + `thread_base.x`) | 512 B | 133 dwords |

All three are bit-exact against deterministic CPU references on the live 780M (max abs error 0, tolerance 1e-5).

### 9.5 Opt-in `NVMTLDriver` wiring and staged `NVMTLDriver.new` verification

`nvmtl_native_driver.h` is the C boundary between `NVMTLObjects.m`/`NVMTLEventSync.m` and `nvmtl_vk.c`:

- **Default unchanged.** `nvmtl_vk_native_optin_process()` caches `NVMTL_COMPUTE_BACKEND=native` **and** not in
  `nvmtl_compute_backend_excluded_process()` (WindowServer, loginwindow, CoreDisplay, Dock, WindowManager). With
  the env unset nothing allocates a record, opens a connection, creates a BO or starts a thread.
- **Pipeline creation.** In the opt-in process only, a Set-0-storage module is compiled through a **private,
  empty `VkPipelineCache`** (created for that one `vkCreateComputePipelines`, `initialDataSize = 0`), so the blob
  read back holds exactly this pipeline's single shader. `nvmtl_radv_extract` decodes it (still requiring
  `shader_objects == 1`, which is now guaranteed rather than hoped for), the ISA is copied into the new
  `nvk_pipeline` native fields, and the private cache is merged into `g_vk_pipe_cache` (`vkMergePipelineCaches`)
  and destroyed. This is what lets a real Metal process with two or more compute kernels use native compute from
  the second pipeline onward; before it, the process-wide cache accumulated every pipeline and extraction failed
  from the second kernel on. A decode/ABI refusal still fails closed to radv, and the copied ISA is freed in
  `nvmtl_vk_pipeline_destroy`.
- **Recording.** The compute encoder still records the RADV command buffer (fallback is always complete) and also
  records CPU-mapped buffers (`setBuffer`/`setBytes`/`setBufferOffset`), dispatch grid/tg/barrier, and
  `encodeSignalEvent`/`encodeWaitForEvent` (at most one of each; a wait not provably ordered by the Metal
  `signaledValue` or a prior committed native signal fails closed). Ordering is explicit: a render, blit or
  acceleration-structure encoder — and a parallel render encoder — latches the command buffer `_nativeIneligible`
  even when no native record exists yet, so a blit or render pass encoded BEFORE the compute encoder can never be
  dropped by a later native commit; `encodeWaitForEvent:`/`encodeSignalEvent:` create the record lazily, so an
  event encoded before the first dispatch is still part of the native submission. Textures, samplers, indirect
  dispatch, SASS kernels, dynamic threadgroup memory, partial `dispatchThreads` tails, non-CPU-mapped buffers and
  mid-CB binding rebinds latch the record ineligible with a reason.
- **Commit.** `nvmtlSubmitWithEvents` tries `nvmtlTryNativeCommit()`: it lazily opens `nvmtl_phxn_c` +
  `nvmtl_native_async`, registers the pipeline ISA, polls already-retired slots (zero timeout, never a wait), builds
  the compact async submit, and on success submits asynchronously and abandons the RADV recording.
  `waitUntilCompleted`, `addCompletedHandler`, `encodeSignalEvent` and `encodeWaitForEvent` are served by the
  existing completion condition/handler queue driven from the retirement callback (`nvmtlFinishNative:`). The
  commit is race-safe against a retirement thread that finishes first: the `Committed`/`Scheduled` transitions are
  skipped once `_executionDone` is set, `_scratch` is cleared only by `nvmtlFinishNative:` (a deferred CB re-stages
  its `setBytes` pointers on the retirement thread), and the app's `MTLSharedEvent` is retained from commit until
  the trampoline has signalled it, so it can never be messaged after deallocation. Any refusal returns `-1`, frees
  the record, leaves the RADV command buffer untouched and increments the exact reason in
  `nvmtl_vk_compute_backend_counts()`.
- **Build.** `src/nmplugin/build.sh` compiles and links `nvmtl_pm4_compute.c`, `nvmtl_radv_binary.c`,
  `nvmtl_native_compute.c`, `nvmtl_native_runtime.c`, `nvmtl_native_async.c` and `nvmtl_pm4_phxn_c.c`;
  `DRIVER_OUT` selects the output path for a staged build.

Staged build check (zero live install): `OUT=build/nmplugin_stage DRIVER_OUT=build/nmplugin_stage/NVMTLDriver.new
sh src/nmplugin/build.sh` → ad-hoc `codesign --force --sign -` → `codesign --verify --strict` says *valid on disk /
satisfies its Designated Requirement*. `otool -L` shows only CoreFoundation, Foundation, IOKit, IOSurface, Metal,
libc++, libobjc, libSystem; `nm -u` has no unresolved `nvmtl`/`phxn` symbol (only IOKit/OS imports resolved by the
linked frameworks). No `src/nmplugin/NVMTLDriver.new` is left untracked. Every DCN anchor in
`tools/build34_dcn_render_write_stage.py` still matches exactly once, the five digests were re-pinned, and
`tests/test_build34_dcn_render_write.py` passes 8/8 (the staged `nvmtl_inflight` keeps `ssReceipt` beside the DCN
observation so the selector-23 receipt accessor still compiles).

Phase 1 limitations (documented, and why the default is untouched): only CPU-mapped buffers are served (staged
copies both ways; driver zero-copy allocation is Phase 2); one wait + one signal event per command buffer; a
command buffer that mixes a compute pass with a render/blit/accel encoder stays on radv; and the staged bundle is
not installed or exercised live in Phase 1.

### 9.6 Live 780M verification (`euid=501`, build 36, zero faults)

All runs sampled the five fault counters and the WindowServer PID before the run and after every submission; every
run ended with all five counters `0` and `WindowServer=204`. No run retried after any hypothetical drift.

**Async multi-CB pipeline** — 64 command buffers per batch, max 16 in flight (`--total 64 --inflight 16`), 50
batches per round, 8 interleaved rounds (alternating native/RADV order). Every CB bit-exact (4096/4096 elements),
callback FIFO order verified, cross-CB event chain, CPU-gated deferred CB and staged live CB all PASS:

| round | Native async median | Native sync median | RADV async median | RADV sync median |
| --- | --- | --- | --- | --- |
| 1 | 10.927 ms/batch (170.7 µs/CB) | 19.715 ms/batch (308.0 µs/CB) | 11.076 ms/batch (173.1 µs/CB) | 19.894 ms/batch (310.8 µs/CB) |
| 2 | 10.991 (171.7) | 19.562 (305.7) | 11.315 (176.8) | 20.055 (313.4) |
| 3 | 11.076 (173.1) | 19.474 (304.3) | 11.456 (179.0) | 20.196 (315.6) |
| 4 | 11.082 (173.2) | 19.644 (306.9) | 11.634 (181.8) | 19.785 (309.1) |
| 5 | 11.315 (176.8) | 19.340 (302.2) | 11.346 (177.3) | 20.591 (321.7) |
| 6 | 10.842 (169.4) | 18.953 (296.1) | 11.094 (173.3) | 19.892 (310.8) |
| 7 | 11.200 (175.0) | 19.633 (306.8) | 10.775 (168.4) | 21.029 (328.6) |
| 8 | 10.977 (171.5) | 20.322 (317.5) | 11.744 (183.5) | 19.844 (310.1) |
| **median of medians** | **11.034 ms/batch (172.4 µs/CB)** | **19.598 ms/batch (306.2 µs/CB)** | **11.331 ms/batch (177.0 µs/CB)** | **19.975 ms/batch (312.1 µs/CB)** |

Read plainly: the depth-16 async ring is **1.78×** faster per CB than synchronous submit-and-wait (172 vs 306
µs/CB) on the native path, and both native and RADV land in the same ~172–177 µs/CB range under the per-submission
sysctl sampling. The synchronous numbers include a full per-CB fence wait, so the win is the pipeline overlap, not
a cheaper kernel. (Each submission also pays five `sysctl` reads + a process scan for the abort discipline, which is
part of both paths' numbers.)

**Native PM4 vs RADV on the three operators** — same SPIR-V, same deterministic inputs, 50 submissions per round,
8 interleaved rounds, bit-exact (max abs err 0):

| mode | round medians native / RADV (ms) | median-of-medians native | median-of-medians RADV | native/RADV |
| --- | --- | --- | --- | --- |
| `matmul` | (per-round list below) | **0.1335 ms** | **0.135 ms** | 0.99× |
| `conv2d` | (per-round list below) | **0.212 ms** | **0.193 ms** | 1.10× |
| `reduce-f32` | (per-round list below) | **0.128 ms** | **0.127 ms** | 1.01× |

Per-round medians (ms): matmul native 0.136, 0.134, 0.131, 0.136, 0.106, 0.133, 0.141, 0.128 / RADV 0.121, 0.156,
0.133, 0.143, 0.143, 0.137, 0.129, 0.133; conv2d native 0.211, 0.212, 0.212, 0.212, 0.212, 0.212, 0.200, 0.212 /
RADV 0.181, 0.206, 0.210, 0.177, 0.182, 0.169, 0.207, 0.204; reduce-f32 native 0.127, 0.158, 0.128, 0.128, 0.128,
0.119, 0.133, 0.128 / RADV 0.133, 0.121, 0.131, 0.126, 0.133, 0.127, 0.126, 0.127. The two paths are within ~10%
and the spreads overlap (native wins 4/8 matmul rounds, 2/8 conv2d rounds, 3/8 reduce-f32 rounds).

**Standalone Metal + MPS baseline** (`tools/native_compute_mps_bench.mm`, `NVMTL_COMPUTE_WAVE_SIZE=32`,
`RADV_PERFTEST` carrying `cs_wave_size=32`, `NVMTL_ALLOW_NN=native_compute_mps_bench`, 50 submissions, bit-exact
max abs err 0, 0 faults):

| MPS kernel | median |
| --- | --- |
| `MPSMatrixMultiplication` 128×128 fp32 | **0.188 ms** |
| `MPSCNNConvolution` 16→16, 32×32, 3×3 pad=1 bias+ReLU | **0.188 ms** |

**Prior regressions re-run on the same live session** (all bit-exact, 0 faults, WindowServer 204):

| mode | result |
| --- | --- |
| `--mode clear --iters 5` | 256/256 dwords, 5 submissions, median 0.137 ms |
| `--mode vecadd --iters 5` | 4096/4096, median 0.157 ms |
| `--mode reduce --iters 5` | 64/64, median 0.147 ms |
| `--mode batch-vecadd --batch 64 --iters 50` | 4096/4096 (`C=A+64*B`), median 0.290 ms (4.530 µs/dispatch) |
| `--mode set0-vecadd --iters 50` | 4096/4096, median 0.139 ms (138.9 µs/dispatch) |
| `--mode set0-batch-vecadd --batch 64 --iters 50` | 4096/4096, median 0.283 ms (4.417 µs/dispatch) |

### 9.7 Offline gates (all green)

| Check | Result |
| --- | --- |
| `build/tests/test_native_compute_backend` (ASan + UBSan) | **PASS — 3223 checks**, 0 failures |
| `make check-native-compute-compile` | OK, 6 translation units, `-Wall -Wextra -Werror` |
| `make check-nmplugin-compile` | OK, `NVMTLDevice.m` + `nvmtl_vk.c` syntax only |
| `make test-core` | OK (37 tests, ASan + UBSan) |
| `make test-security` | OK (26 tests) |
| `tests/test_build34_dcn_render_write.py` (with `VULKAN_HEADERS`) | OK (8 tests) |
| `python3 tools/radv_isa_extract.py --selftest` | OK (11 checks) |
| `native-compute-probe-dry-run{,-stage1c,-batch,-set0,-stage2d}` | PASS, zero IOKit; matmul/conv2d/reduce-f32/async-pipeline CP-walk + ABI classification |
| `make native-compute-kernels-extract-stage2d` re-run | byte-identical (SHA-256 matches for all 7 headers) |
| staged `src/nmplugin/build.sh` + `codesign --verify --strict` | valid bundle, clean Mach-O linkage; not installed |

The new async suite covers: basic submit/drain/stats, 64-CB ring wrap over the depth-16 ring, full-ring
backpressure with a blocked 17th submit, strict FIFO `on_complete` order, cross-CB event wait/signal ordering with
deterministic deferral, VMID A poison/foreign-address refusal with zero submits, submit/wait/timeout transport
failures, validation refusals (Wave64, bad binding, missing host), close with a deferred slot (0 leaked mock BOs),
Set-0 multi-scalar encoding, and the Set-0 classifier/eligibility/refusal matrix for all three kernels.

### 9.8 Phase 2 atomic live-deployment checklist (NOT performed in Phase 1)

Phase 1 deliberately changes no live path. Before any live driver deployment, with explicit owner approval:

1. **Preflight live state, read-only:** `kextstat`/`ioreg -rn PhxBringup`/`ioreg -rn PhxAccel`, `sysctl debug.phx*`,
   `pgrep -x WindowServer`, and confirm `kKextBuild == 36` and `PhxBringup` build 36. Record all five fault
   counters as the abort baseline.
2. **Rebuild over the exact live source:** stage `NVMTLDriver.new` with `DRIVER_OUT` (never in-place), ad-hoc sign,
   `codesign --verify --strict`, `otool -L`, and `nm -u` audit; record its SHA-256. Confirm no `NVMTLDriver.new`
   is left in the source tree.
3. **Atomic swap only:** back up the live bundle and keep the rollback command ready; replace via staged temp +
   `renamex_np(..., RENAME_SWAP)` (never overwrite or `codesign` in place on the live bundle — WindowServer
   `SIGBUS`). Preserve the relative placement of `libnvmtl_translate.dylib`/aux frameworks.
4. **Regenerate trust state:** run `tools/security/gen-cdhash-manifest.py --emit-trust-list-kext` and rebuild
   AuxKC **preserving every existing AuxKC kext**; do not touch EFI, NVRAM, SIP, AMFI or `PhxBringup`/PhxAccel.
   Any `nvrm610.conf` edit must be strictly in-place to preserve its hardlink inode.
5. **Wave32 interlock stays on:** every opt-in test process carries `NVMTL_COMPUTE_WAVE_SIZE=32`, `RADV_PERFTEST`
   with the Wave32 token, and a scoped `NVMTL_ALLOW_NN=<exact process name>` (never `1`/`all`/`*`). Do not use
   `WindowServer`, a graphics/video process, or a Wave64 kernel as a test target.
6. **Single-kernel compute smoke test first:** use a minimal Metal compute app with only CPU-mapped buffers and
   `NVMTL_COMPUTE_BACKEND=native` scoped to that exact process name. Verify bit-exact output, `PhxNativeABI`
   native submits > 0, fallback counters 0 for eligible dispatches, and that graphics/video/texture/sampler/
   indirect/Wave64 work still routes to radv. Sample the five fault counters and WindowServer PID before and after
   every submission; any drift aborts immediately (exit 9) with no retry.
7. **Rollback:** restore the backed-up bundle with the same atomic swap, restore/re-sign `NMTrustList.kext` +
   AuxKC if changed, and re-check `debug.phx*` + WindowServer. Do not reboot or reset NVRAM without separate owner
   approval.

### 9.9 Stage 2D Phase 2 — live end-to-end Metal API verification (NVMTLDriver ADEB654B)

Phase 2A r2 was deployed atomically and accepted end-to-end against the real Metal API on the live 780M. Every
number below is from one process run of `build/tools/native_compute_metal_e2e --iters 20` with
`NVMTL_COMPUTE_BACKEND=native NVMTL_COMPUTE_WAVE_SIZE=32 RADV_PERFTEST` carrying the Wave32 token, after
`kextstat`/`ioreg`/`sysctl debug.phx*` preflight confirmed `kKextBuild == 36` and all five fault counters `0`.

**The two live-discovered root causes fixed in r2** (both kept native routing at zero dispatches in Phase 2A r1):

1. **`OpLoad` opcode misnumbering.** `nvmtl_native_abi.h` classified SPIR-V opcode **59** as `OpLoad`; 59 is
   `OpVariable` and `OpLoad` is **61**. A `PushConstant` variable whose result id happened to equal the
   `PushConstant` storage class (9) matched itself and corrupted `pc_scalar_mask` to `0xFFFFFFFF`. Fixed by adding
   `NVMTL_SPV_OP_LOAD = 61` and a regression test for the `pc_var_id == 9` case.
2. **Un-lowered `ag_src` Set-0 classification and per-`tg` Wave32 ISA.** The classifier was run against the
   *lowered* compute shader, which rewrites Set-0 storage buffers into the Binding-640 address table and was
   therefore correctly refused. r2 classifies the **un-lowered `ag_src`** module at compute-pipeline creation and
   stores a copy plus its Set-0 binding mask; non-SET0 refusals now report `TEXTURE` / `NON_BUFFER_BINDING` /
   `DISABLED` instead of a false `WAVE_SIZE`. Native ISA is compiled lazily at commit, per (pipeline, threadgroup
   shape), from the un-lowered SPIR-V against a clean `0..N-1` Set-0 descriptor layout and a private empty
   `VkPipelineCache`, with `SpecId 0..2 = tg` and `requiredSubgroupSize = 32`; wave32, the Set-0 userdata ABI and
   the push-constant count are verified before the ISA is cached in VMID B. The RADV pipeline stays on the lowered
   module unchanged.

**Live end-to-end result: PASS, 100%.**

| metric | result |
| --- | --- |
| `dispatches_native` | **417 / 417** expected (100%) |
| texture/sampler fallback | 1 (fail-closed, output correct) |
| indirect-dispatch fallback | 1 (fail-closed, output correct) |
| VMID leaks | **0** |
| wave-size refusals | **0** |
| fault counters / WindowServer | all five `0`, PID **204** unchanged |

All four distinct MSL pipelines compiled per-(pipeline, `tg[3]`) Wave32 Set-0 ISA in the same process:

| pipeline | shape | Set-0 bufs | pc words | USER_SGPR | ISA | bit-exact | native median | RADV median |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| `vecadd_f32` | `tg 64×1×1` | 3 | 1 | 2 | 22 dwords | 4096/4096 | **0.124 ms** | 0.143 ms (native 13.3% faster) |
| `scale_bias_f32` | `tg 64×1×1` | 2 | 1 | 2 | 19 dwords | 4096/4096 | **0.140 ms** | 0.149 ms (native 6.0% faster) |
| `matmul_128_f32` | `tg 16×16×1`, LDS + barrier | 3 | 4 | 5 | 656 dwords | 16384/16384 | 0.176 ms | 0.149 ms |
| `accum_f32` ×16 chained | 15 `memoryBarrierWithScope`, 1 CB | 2 | 1 | 2 | 19 dwords | 4096/4096 | 0.825 ms | — |

- **Async 16-CB pipeline:** 16/16 completion handlers in FIFO order, 16×4096 elements bit-exact, median
  **1.975 ms/batch (123.4 µs/CB)** versus RADV **0.804 ms/batch (50.3 µs/CB)** — the native path stages copies
  where RADV uses its own native BOs, so this is a copy-cost gap, not a submission-cost gap.
- **`MTLSharedEvent` 2-CB chain** (`vecadd` → `scale_bias`): 4096/4096 bit-exact, `signaledValue = 1`.
- **Fail-closed fallbacks:** mixed `blit → compute` (blit 4096/4096 intact, compute 4096/4096 OK), texture-bound
  (256/256 OK, 1 fallback), indirect dispatch (4096/4096 OK, 1 fallback).
- **Default paths unchanged:** `NVMTL_COMPUTE_BACKEND=radv` (`--iters 20`) and the unset default (`--iters 5`)
  both report `optin=0`, `runtime_opened=0`, `dispatches_native=0`, all five groups bit-exact, 0 faults.
- **Live health after the run:** WindowServer PID 204 unchanged; 3-layer async zero-copy active (`1/1/1/1/1`,
  `zc_flips=272435`, `zc_faults=0`); all five fault counters `0`; `kKextBuild=36`.

**Atomic deployment and trust state.** The staged bundle was built with `DRIVER_OUT`, ad-hoc signed,
`codesign --verify --strict`-validated, audited with `otool -L` / `nm -u`, and swapped in with
`renamex_np(..., RENAME_SWAP)` — never overwritten or re-signed in place. The live bundle is **ADEB654B**
(CDHash **2d4b9e38**). `NMTrustList.kext` was regenerated via
`tools/security/gen-cdhash-manifest.py --emit-trust-list-kext` and the AuxKC rebuilt preserving **all 5 existing
AuxKC kexts** (count verified after the rebuild). EFI, NVRAM, SIP, AMFI, `PhxBringup` and `PhxAccel` were not
touched.

**Rollback scripts (kept on the host, both tested for syntax):**

| script | restores |
| --- | --- |
| `/private/var/db/nullarc-stage2d-20261216-r2/rollback-stage2d-r2.sh` | r2 (ADEB654B) → **2B887DC4** (Phase 2A r1) |
| `/private/var/db/nullarc-stage2d-20261216/rollback-stage2d.sh` | r2 → the original **Wave 3 13F89A9B** |

Both use the same atomic `RENAME_SWAP` path, re-run the CDHash manifest + AuxKC rebuild preserving all existing
kexts, and re-sample `debug.phx*` and the WindowServer PID afterwards. Neither reboots nor resets NVRAM.

## 10. P0 — zero-copy unified BO path (persistent VMID B Shared buffers, userspace only)

Phase 3 of the native compute work turned the Stage 2D copy-cost gap into a userspace zero-copy path without any
kext change (`kKextBuild` remains 36). Full detail, state machine invariants, staged audit, 780M A/B table and
the owner-approval deployment checklist are in **`docs/NATIVE-COMPUTE-ZEROCOPY.md`**. Summary:

- **Why Route B.** `PhxBringup` build 36 gives VMID A (RADV) and VMID B (native) separate GPUVM page tables and has
  no host/userptr import into VMID B; a single physical page mapped in CPU + both VMIDs would need a kernel change.
  The userspace design therefore keeps a persistent VMID B BO per plain `StorageModeShared` `MTLBuffer`
  (`<= 64 MiB`) in an opt-in `NVMTL_COMPUTE_BACKEND=native` process. Its CPU map **is** `-[MTLBuffer contents]` from
  creation, so CPU access and native compute submissions are zero-copy; the RADV VMID A copy remains as the
  graphics/blit/fallback fallback and its address stays registered as VMID A poison.
- **Coherence (`nvmtl_native_buf_coh.h`).** Explicit `BOTH_CLEAN` / `NATIVE` / `RADV` states plus
  `in_flight_native_refs` and `in_flight_radv_refs`. Pure native streams copy nothing; entering a RADV part drains
  native references and copies B→A when needed, retiring the RADV part writes A→B back; a buffer released while
  native submissions are in flight has its VMID B BO freed only after the last retirement (no GPU UAF).
  `nvmtl_native_async` gained single-pass Set-0 table build/encode, staged-only staging/drain loops, O(1) arena
  release and a poison-list bounds/hint fast path; the driver replaced per-CB `calloc` with stack dispatch storage
  and a pooled completion context. The default `radv`/unset path creates no BO, no connection and no thread.
- **Offline validation.** `make test-native-compute-backend` passes: the existing suite (3228 checks) plus the new
  `tests/test_native_compute_zerocopy.c` (333 checks) under ASan + UBSan — state-machine enumeration, 16-CB
  zero-copy (`staged_copies == 0`, `zero_copy_bindings > 0`, FIFO, backpressure), `MTLSharedEvent` chain, mixed
  `blit → compute → blit` / texture / indirect fallbacks, deferred release, VMID A poison refusal, and default-radv
  no-op. `make check-native-compute-compile` (6 TUs, `-Wall -Wextra -Werror`), `check-nmplugin-compile` and
  `check-native-compute-r3n` all pass. The staged `NVMTLDriver.new` builds, ad-hoc signs and
  `codesign --verify --strict` passes with only system frameworks in `otool -L` and no unresolved
  `nvmtl*`/`phxn*` symbols in `nm -u` (SHA-256 `5a00b9566dea2676591995d34a03d4b74ab8d15e7b1d426dc9465cd01197fce2`;
  not installed; `/tmp/nvmtl-p0-stage` removed).
- **Live 780M A/B (euid=501, build 36, non-invasive direct `nvmtl_native_async` + `nvmtl_pm4_phxn_c`, 16-CB async
  batch, 20 alternating rounds, 100% bit-exact, 0 faults, WindowServer 204 unchanged):**

  | size | staged | zero-copy | RADV Metal reference |
  | --- | --- | --- | --- |
  | 16 KiB (4096 × 32-bit) | 1.294 ms/batch (80.9 µs/CB) | **0.407 ms/batch (25.4 µs/CB)** | 0.907 ms/batch (56.7 µs/CB) |
  | 256 KiB (65536 × 32-bit) | 6.594 ms/batch (412.1 µs/CB) | **0.464 ms/batch (29.0 µs/CB)** | 0.905 ms/batch (56.6 µs/CB) |

  Zero-copy (`staged_copies == 0`, `zero_copy_bindings = 960` per 20-round group) is 3.18× / 14.2× faster than
  staged and 2.23× / 1.95× faster than RADV at 16 KiB / 256 KiB in the direct harness. The live bundle was **not**
  replaced; the staged bundle awaits owner approval under the checklist in `docs/NATIVE-COMPUTE-ZEROCOPY.md` §5.
