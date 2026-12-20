/*
 * PhxVcnABI.h — the non-root VCN 4.0.2 decode ABI (Item #36 Milestone 2).
 *
 * Additive on the "N48N" ABI 1.12: no existing selector, flag or structure changes. The VCN engine is owned by
 * the kernel; an unprivileged connection only ever submits an RDECODE command buffer (an IB) that is mapped in
 * its own GPUVM Space. The single unified ring, the firmware-shared page, the fence page, the stack and the VCN
 * context live in kernel-private VMID 0 and are NEVER mapped into a client's Space, so an unprivileged ctx_out
 * carries no ring/wb/doorbell address (all zero).
 *
 * The client's buffers are the existing, RADV-proven allocation path: PHXN_SEL_BOCREATE (3) allocates, PHXN_SEL_GEMVA
 * (5) maps into the connection's GPUVM context (the same vmid VCN_CTX answers) and the memory-type
 * mapping (clientMemoryForType) gives the CPU map. VCN_SUBMIT is validated exactly like doSubmit: ib_va
 * canonical, 4-byte aligned, covered by an EXEC map.
 *
 * Additive coherent all-MC mode (PHXN_VCN_F_COHERENT_MC): instead of a GPUVM Space, VCN_CTX CREATE allocates a
 * bounded kernel-owned VRAM arena and returns its MC base/size (vmid 0). The client builds every pointer in the IB
 * as an arena MC address and fills the arena through selector 126; the kernel emits INDIRECT_BUFFER with vmid 0 and
 * no VM-flush prefix, which is exactly the hardware-proven vcndecode --live scheme. The GPUVM path above is
 * unchanged when the flag is absent.
 *
 * Cross-references: docs/BUILD34-VIDEO-DECODE.md, the VCN 4.0.2 unified-queue register/plan data in
 * src/amd/phx_vcn40.h, and the ring packet encoders in src/phxbringup/PhxVcnQueue.h.
 */
#ifndef PHX_VCN_ABI_H
#define PHX_VCN_ABI_H

#include <stdint.h>

/* ---- capability negotiation (additive; the ABI 1.12 bits are untouched) ------------------------------------- */
#define PHXN_HELLO_F_VCN        (1u << 11)  /* request VCN decode in HELLO */
#define PHXN_HELLO_F_VCN_GPUVMB (1u << 12)  /* request dynamic VCN GPUVM BO mode in HELLO */
#define PHXN_INFO_VCN           (1u << 9)   /* VCN implemented and debug.phx_vcn_vt != 0 */
#define PHXN_INFO_VCN_GPUVMB    (1u << 10)  /* dynamic VCN GPUVM BO mode usable (debug.phx_vcn_gpuvm != 0) */
#define PHXN_VCN_ABI            1u          /* returned in phxn_info.reserved[3] when PHXN_INFO_VCN is set */
/* Additive VCN pool-bytes exposure (VCN-TAKEOVER-06). com.apple.WebKit.GPUProcess.sb denies
 * iokit-get-properties, so the live pool budgets are also carried over the already-permitted
 * user-client selectors. ABI-compatible: phxn_info stays 192 B and phxn_vcn_stats_out stays 48 B;
 * an older kext leaves these reserved words zero, and an older client ignores them.
 *   PHXN_SEL_QUERYINFO: phxn_info.reserved[1] == PHXN_VCN_POOLS_ABI advertises this layout and
 *       phxn_info.reserved[0] carries the coherent all-MC arena pool bytes
 *       ("phx-vcn-arena-pool-bytes", uint32 saturated; 0 = unavailable).
 *   PHXN_SEL_VCN_STATS (handle 0, device-wide): phxn_vcn_stats_out.reserved carries the dynamic
 *       VCN GPUVM pool bytes ("phx-vcn-gpuvm-pool-bytes", uint64; 0 = unavailable). */
#define PHXN_VCN_POOLS_ABI      1u

/* ---- selectors (additive) ------------------------------------------------------------------------------------ */
enum {
    PHXN_SEL_VCN_CTX         = 120,  /* struct in phxn_vcn_ctx_in (64) -> struct out phxn_vcn_ctx_out (64) */
    PHXN_SEL_VCN_CTX_RELEASE = 121,  /* scalar in [0] handle -> scalar out [0] status (alias of 120/op=2) */
    PHXN_SEL_VCN_SUBMIT      = 122,  /* struct in phxn_vcn_submit_in (32) -> struct out phxn_vcn_submit_out (24) */
    PHXN_SEL_VCN_WAIT        = 123,  /* struct in phxn_vcn_wait_in (16) -> struct out phxn_vcn_wait_out (16) */
    PHXN_SEL_VCN_STATS       = 124,  /* scalar in [0] handle -> struct out phxn_vcn_stats_out (48) */
    PHXN_SEL_VCN_STAGE_FW    = 125,  /* root only: stage/load vcn_4_0_2.bin into the PSP TMR (no phxdebug needed) */
    PHXN_SEL_VCN_ARENA_IO    = 126,  /* coherent-MC contexts only: bounded CPU copy to/from the arena (unprivileged) */
    PHXN_SEL_VCN_BULK_IO     = 127,  /* coherent-MC: one bulk BO <-> arena copy with a single cache drain */
    PHXN_SEL_VCN_BO          = 130,  /* dynamic VCN GPUVM contexts: create/free/query one kernel VCN BO (64 B) */
    PHXN_SEL_VCN_BO_IO       = 131,  /* dynamic VCN GPUVM: copy BO <-> connection Sys BO via one staging BO (56 B) */
};

/* ---- bounds (checked before any allocation or state change) -------------------------------------------------- */
#define PHXN_VCN_MAX_CTX          8u           /* live contexts per connection */
#define PHXN_VCN_MAX_TOTAL_CTX    64u          /* device-wide context table */
#define PHXN_VCN_MAX_IB_DW        (256u * 1024u)   /* 1 MiB of RDECODE IB */
#define PHXN_VCN_MIN_RING_DW      256u
#define PHXN_VCN_MAX_RING_DW      4096u
#define PHXN_VCN_DEFAULT_RING_DW  1024u
#define PHXN_VCN_MAX_DPB          32u
#define PHXN_VCN_MAX_WAIT_MS      3000u
#define PHXN_VCN_MAX_ARENA        (512ull << 20)  /* one context's charged arena (1080p/4K Main10 fit; abuse does not) */
#define PHXN_VCN_MAX_MC_ARENA     (128ull << 20)  /* one coherent-MC arena / per-connection quota; the device pool is the BAR0 aperture (see vcn_arena.h), capped at 2 x this */
#define PHXN_VCN_MAX_INFLIGHT     8u
#define PHXN_VCN_MAX_DIM          8192u
/* Dynamic per-BO VCN GPUVM (PHXN_VCN_F_GPUVM_BO, Stage 1): each Transport allocation is an independent
 * kernel-mapped BO in the shared VCN 4-level page table. 512 MiB per BO, 1 GiB per context, 2 GiB per
 * connection; selector 131 moves at most 32 MiB per call. */
#define PHXN_VCN_MAX_BO_BYTES     (512ull << 20)
#define PHXN_VCN_BO_CTX_CAP       (1ull << 30)
#define PHXN_VCN_BO_CONN_CAP      (2ull << 30)
#define PHXN_VCN_BO_IO_MAX        (32u << 20)
#define PHXN_VCN_MAX_TOTAL_BO     256u
#define PHXN_VCN_MAX_BO_PER_CONN  128u

#define PHXN_VCN_F_GPUVM          (1u << 0)   /* isolated GPUVM mode; one of the two client-visible modes */
#define PHXN_VCN_F_MC             (1u << 1)   /* debug-only linear mode: root AND phxdebug=1 */
/* Coherent all-MC arena mode (additive, allowed for an unprivileged caller). VCN_CTX CREATE allocates a bounded,
 * kernel-owned, physically-contiguous VRAM arena and returns its MC base in ctx_out.arena_va and its size in
 * ctx_out.arena_bytes (vmid 0). The client lays the IB, message, bitstream, DPB and output out at offsets inside
 * that arena, so every address the IB carries is `fbMcBase + vramOffset` -- exactly the proven vcndecode --live
 * scheme. The arena is not a GPUVM Space: no MMHUB page tables are involved and the packet is emitted with vmid 0
 * and no VM-flush prefix. Bind the mode with selectors 120 (create) and 126 (arena I/O). */
#define PHXN_VCN_F_COHERENT_MC    (1u << 2)
/* Optional encode-context marker (additive, combinable with PHXN_VCN_F_COHERENT_MC or PHXN_VCN_F_GPUVM):
 * runs on the same VCN 4.0.2 unified ring and accounts submissions in debug.phx_vcn_encodes / phx-vcn-encodes. */
#define PHXN_VCN_F_ENCODE         (1u << 3)
/* Dynamic per-BO VCN GPUVM mode (additive, unprivileged, mutually exclusive with F_GPUVM / F_MC /
 * F_COHERENT_MC; combinable with F_ENCODE). The context owns no contiguous arena: every buffer is a kernel
 * VCN BO mapped at a GPU VA in the shared VCN page table and run under the context's MMHUB VMID 8..15.
 * Selectors 130 (PHXN_SEL_VCN_BO) and 131 (PHXN_SEL_VCN_BO_IO) manage its BOs. Gated by debug.phx_vcn_gpuvm
 * (default 0: create/selectors fail closed with Unsupported). */
#define PHXN_VCN_F_GPUVM_BO       (1u << 4)
/* ctx_out.reserved bit (OUTPUT-only): the context is dynamic VCN GPUVM; arena_va/arena_bytes are 0, vmid is 0. */
#define PHXN_VCN_CTX_F_GPUVM_BO   (1u << 1)
/* ctx_out.reserved bit (an OUTPUT-only flag; the input `reserved` words must stay zero): the context is coherent
 * all-MC, `arena_va` is an MC address (not a GPU VA), `arena_bytes` is the arena's length, and `vmid` is 0. */
#define PHXN_VCN_CTX_F_MC_ARENA   (1u << 0)

enum { PHXN_VCN_OP_CREATE = 1, PHXN_VCN_OP_RELEASE = 2 };

/* ---- wire structs: native little-endian x86_64, reserved words MUST be zero ----------------------------------- */
struct phxn_vcn_ctx_in {
    uint32_t abi;            /* PHXN_VCN_ABI */
    uint32_t op;             /* PHXN_VCN_OP_CREATE | PHXN_VCN_OP_RELEASE */
    uint32_t handle;         /* RELEASE: the handle; CREATE: 0 */
    uint32_t codec;          /* 'avc1' | 'hvc1' */
    uint32_t coded_width;    /* 16..8192, even */
    uint32_t coded_height;   /* 16..8192, even */
    uint32_t bit_depth;      /* 8 | 10 (10 only for hvc1) */
    uint32_t dpb_slots;      /* 1..32 */
    uint32_t ring_dwords;    /* 0 (device default) or 256..4096, power of two */
    uint32_t flags;          /* PHXN_VCN_F_GPUVM (required unprivileged); F_MC debug-only */
    uint32_t reserved[6];
};
static_assert(sizeof(struct phxn_vcn_ctx_in) == 64, "phxn_vcn_ctx_in is 64 B");

struct phxn_vcn_ctx_out {
    uint32_t handle;         /* 1..PHXN_VCN_MAX_CTX, stable until release/close */
    uint32_t vmid;           /* the GPUVM context (8..15) the VCN runs under */
    uint32_t ring_dwords;    /* the kernel ring geometry (diagnostic; clients never write it) */
    uint32_t wb_dwords;      /* the kernel fence page geometry (diagnostic) */
    uint64_t ring_va;        /* diagnostic; 0 for an unprivileged caller (kernel-private VMID 0) */
    uint64_t wb_va;          /* diagnostic; 0 for an unprivileged caller (kernel-private VMID 0) */
    uint64_t arena_bytes;    /* coherent-MC: the arena length in bytes (else 0: the client owns its BOs) */
    uint64_t arena_va;       /* coherent-MC: the arena's MC base address, for building in-IB pointers (else 0) */
    uint32_t doorbell_offset;/* diagnostic; 0 for an unprivileged caller */
    uint32_t power_state;    /* 1 = the VCN is powered */
    uint32_t status;         /* 0 = Ok, else a phx::Status value */
    uint32_t reserved;       /* output flags: PHXN_VCN_CTX_F_MC_ARENA when this is a coherent all-MC context */
};
static_assert(sizeof(struct phxn_vcn_ctx_out) == 64, "phxn_vcn_ctx_out is 64 B");

struct phxn_vcn_submit_in {
    uint32_t handle;
    uint32_t ib_dwords;      /* 1..PHXN_VCN_MAX_IB_DW */
    uint32_t timeout_ms;     /* 1..PHXN_VCN_MAX_WAIT_MS */
    uint32_t flags;          /* 0 */
    uint64_t ib_va;          /* GPU VA of the client's RDECODE IB, 4-byte aligned, under this GPUVM */
    uint64_t reserved;
};
static_assert(sizeof(struct phxn_vcn_submit_in) == 32, "phxn_vcn_submit_in is 32 B");

struct phxn_vcn_submit_out {
    uint32_t fence_seq;      /* per-context monotonic, never 0 */
    uint32_t status;         /* 0 = Ok, else a phx::Status value */
    uint64_t retired_seq;    /* newest retired sequence at submit time */
    uint64_t reserved;
};
static_assert(sizeof(struct phxn_vcn_submit_out) == 24, "phxn_vcn_submit_out is 24 B");

struct phxn_vcn_wait_in {
    uint32_t handle;
    uint32_t timeout_ms;     /* 0 = non-blocking poll; 1..3000 otherwise */
    uint64_t fence_seq;
};
static_assert(sizeof(struct phxn_vcn_wait_in) == 16, "phxn_vcn_wait_in is 16 B");

struct phxn_vcn_wait_out {
    uint32_t state;          /* 0 retired, 1 pending, 2 faulted */
    uint32_t status;
    uint64_t retired_seq;
};
static_assert(sizeof(struct phxn_vcn_wait_out) == 16, "phxn_vcn_wait_out is 16 B");

struct phxn_vcn_stats_out {
    uint64_t decodes;        /* accepted decode submissions (this context when handle != 0) */
    uint64_t errors;         /* rejected/timed-out/recovered (this context when handle != 0) */
    uint32_t power_state;    /* device-wide */
    uint32_t ctx_active;     /* device-wide live contexts */
    uint32_t power_ref;      /* device-wide power reference count */
    uint32_t resets;         /* device-wide recovery resets */
    uint64_t retired_seq;    /* this context's newest retired (0 for device-wide) */
    uint64_t reserved;       /* out: phx-vcn-gpuvm-pool-bytes when QUERYINFO advertises PHXN_VCN_POOLS_ABI */
};
static_assert(sizeof(struct phxn_vcn_stats_out) == 48, "phxn_vcn_stats_out is 48 B");

/* ---- coherent all-MC arena I/O (selector 126, PHXN_SEL_VCN_ARENA_IO) ---------------------------------------- */
/* A bounded CPU copy into/out of one coherent-MC context's arena. The same struct is the input and the output:
 *   direction 1 (write): the kernel copies in.data[0..bytes) to arena[offset .. offset+bytes);
 *   direction 0 (read):  the kernel copies arena[offset .. offset+bytes) into out.data[0..bytes).
 * `out.reserved[0]` carries the phx::Status value and `out.bytes` the number of bytes copied (0 on failure). A caller
 * with a larger buffer issues consecutive calls. The copy is bounded to one page so it never blocks the Device
 * for long and every offset is checked against the arena the handle owns. Only a coherent-MC context accepts it. */
#define PHXN_VCN_ARENA_IO_MAX     1024u
struct phxn_vcn_arena_io {
    uint32_t handle;         /* the VCN_CTX handle (local, 1..PHXN_VCN_MAX_CTX) */
    uint32_t direction;      /* 0 = read (arena -> data), 1 = write (data -> arena) */
    uint32_t offset;         /* byte offset inside the arena, 4-byte aligned */
    uint32_t bytes;          /* 1..PHXN_VCN_ARENA_IO_MAX */
    uint32_t reserved[4];    /* input: MUST be zero; output: [0] = phx::Status of the copy */
    uint8_t  data[PHXN_VCN_ARENA_IO_MAX];   /* write payload; read result */
};
static_assert(sizeof(struct phxn_vcn_arena_io) == 1056, "phxn_vcn_arena_io is 1056 B");

/* ---- bulk BO <-> arena transfer (selector 127, PHXN_SEL_VCN_BULK_IO) ---------------------------------------- */
/* One copy of up to PHXN_VCN_BULK_IO_MAX bytes between a Sys BO this same connection created (selector 3) and one
 * coherent-MC context's VRAM arena. It is the bulk form of selector 126: instead of one IOKit round trip and one
 * HDP drain per 1024 bytes, the whole range moves with ONE drain. A 1080p NV12 readback (3,110,400 bytes) becomes
 * one call instead of ~3,038.
 *
 *   op 1 (BO_TO_ARENA): copy bo[bo_offset .. +bytes) into arena[arena_offset .. +bytes)
 *   op 2 (ARENA_TO_BO): copy arena[arena_offset .. +bytes) into bo[bo_offset .. +bytes)
 *
 * `bo_handle` is a userspace BO handle of THIS connection; the kernel resolves it through the connection's own
 * BoTable, so a handle belonging to another client is simply not found. The BO must be a kernel-backed Sys BO
 * (Backing::Sys with a kernel mapping); Host/Uma/Shared BOs have no kernel view and answer Unsupported. Both
 * offsets must be 4-byte aligned and the range must lie entirely inside the BO and inside the arena. `status`
 * carries the phx::Status value and `copied` the number of bytes moved (0 on failure).
 *
 * Selector 126 stays exactly as it was: small inline writes keep working against an older kernel, and this op is
 * refused with Unsupported by a kernel that predates it. */
#define PHXN_VCN_BULK_IO_MAX      (32u << 20)   /* one call moves at most 32 MiB; the arena itself is <= 128 MiB */
enum { PHXN_VCN_BULK_BO_TO_ARENA = 1, PHXN_VCN_BULK_ARENA_TO_BO = 2 };
struct phxn_vcn_bulk_io {
    uint32_t handle;         /* the VCN_CTX local handle (1..PHXN_VCN_MAX_CTX) */
    uint32_t op;             /* PHXN_VCN_BULK_BO_TO_ARENA | PHXN_VCN_BULK_ARENA_TO_BO */
    uint32_t bo_handle;      /* this connection's Sys BO (selector 3) */
    uint32_t bytes;          /* 1..PHXN_VCN_BULK_IO_MAX */
    uint64_t arena_offset;   /* byte offset inside the arena, 4-byte aligned */
    uint64_t bo_offset;      /* byte offset inside the BO, 4-byte aligned */
    uint32_t status;         /* out: phx::Status of the copy */
    uint32_t copied;         /* out: bytes copied (0 on failure) */
};
static_assert(sizeof(struct phxn_vcn_bulk_io) == 40, "phxn_vcn_bulk_io is 40 B");

/* ---- dynamic VCN GPUVM BO management (selector 130, PHXN_SEL_VCN_BO) ----------------------------------------- */
/* CREATE: the kernel allocates a page-aligned VCN GPUVM BO of `size` bytes (rounded to 4 KiB), maps it into the
 * shared VCN page table at a kernel-assigned 4 KiB-aligned `va`, and returns a connection-local `bo_handle`
 * (1..PHXN_VCN_MAX_BO_PER_CONN). FREE: releases the BO (deferred/quarantined if the GPU may still reference
 * it). QUERY: returns va/size of a live BO. All flags/ops require a PHXN_VCN_F_GPUVM_BO context and
 * debug.phx_vcn_gpuvm != 0; otherwise Unsupported. `reserved[]` must be zero. */
enum { PHXN_VCN_BO_OP_CREATE = 1, PHXN_VCN_BO_OP_FREE = 2, PHXN_VCN_BO_OP_QUERY = 3 };
#define PHXN_VCN_BO_F_EXEC        (1u << 0)  /* IB code fetch allowed (IB BO only) */
#define PHXN_VCN_BO_F_READ        (1u << 1)
#define PHXN_VCN_BO_F_WRITE       (1u << 2)
#define PHXN_VCN_BO_F_NO_HIGH_UMA (1u << 3)  /* force PHX_OS_MEM_SYS_PAGES backing (diagnostics/tests) */
struct phxn_vcn_bo {
    uint32_t abi;          /* PHXN_VCN_ABI */
    uint32_t handle;       /* VCN context local handle 1..PHXN_VCN_MAX_CTX */
    uint32_t op;           /* PHXN_VCN_BO_OP_* */
    uint32_t flags;        /* CREATE: PHXN_VCN_BO_F_*; others 0 */
    uint64_t size;         /* CREATE in: bytes requested; out/QUERY: allocated bytes */
    uint64_t alignment;    /* CREATE: 0 (4 KiB default) or power of two 4 KiB..2 MiB; others 0 */
    uint64_t va;           /* out/QUERY: GPU VA in the VCN page table (0 on failure) */
    uint32_t bo_handle;    /* out CREATE / in FREE, QUERY */
    uint32_t status;       /* out: phx::Status */
    uint32_t reserved[4];  /* input MUST be zero */
};
static_assert(sizeof(struct phxn_vcn_bo) == 64, "phxn_vcn_bo is 64 B");

/* ---- VCN GPUVM BO <-> connection Sys BO copy (selector 131, PHXN_SEL_VCN_BO_IO) ----------------------------- */
/* One copy of up to PHXN_VCN_BO_IO_MAX bytes between a VCN GPUVM BO (selector 130) and a kernel-backed Sys BO
 * this same connection created (selector 3, pinned through BoTable::pinSys). op 1 (`BO_TO_STAGING`) copies
 * BO[bo_offset..+bytes) into staging[staging_offset..]; op 2 (`STAGING_TO_BO`) copies the reverse. Offsets and
 * bytes must be contained in their buffers; offsets must be 4-byte aligned. */
enum { PHXN_VCN_BO_IO_BO_TO_STAGING = 1, PHXN_VCN_BO_IO_STAGING_TO_BO = 2 };
struct phxn_vcn_bo_io {
    uint32_t handle;           /* VCN context local handle */
    uint32_t op;               /* PHXN_VCN_BO_IO_* */
    uint32_t bo_handle;        /* VCN GPUVM BO handle (selector 130) */
    uint32_t staging_handle;   /* this connection's Sys BO (selector 3) */
    uint64_t bo_offset;        /* offset inside the VCN BO, 4-byte aligned */
    uint64_t staging_offset;   /* offset inside the staging BO, 4-byte aligned */
    uint32_t bytes;            /* 1..PHXN_VCN_BO_IO_MAX */
    uint32_t status;           /* out: phx::Status */
    uint32_t copied;           /* out: bytes copied (0 on failure) */
    uint32_t reserved[3];      /* input MUST be zero */
};
static_assert(sizeof(struct phxn_vcn_bo_io) == 56, "phxn_vcn_bo_io is 56 B");

/* VCN_CTX_RELEASE scalar status values mirror phx::Status (0 Ok, ...); the IOReturn maps it in one place. */

/* Codec four-character codes and wait states shared with userspace transports. */
#define PHXN_VCN_CODEC_AVC1   0x61766331u  /* 'avc1' */
#define PHXN_VCN_CODEC_HVC1   0x68766331u  /* 'hvc1' */
#define PHXN_VCN_CODEC_VP9    0x76703039u  /* 'vp09' */
#define PHXN_VCN_CODEC_AV1    0x61763031u  /* 'av01' */
#define PHXN_VCN_WAIT_RETIRED 0u
#define PHXN_VCN_WAIT_PENDING 1u
#define PHXN_VCN_WAIT_FAULTED 2u

struct phxn_vcn_stage_fw_in {
    uint32_t abi;           /* PHXN_VCN_ABI */
    uint32_t fw_type;       /* 13 = VCN, 49 = VCN0 RAM (DPG) */
    uint32_t offset;        /* byte offset into the kernel fw staging buffer */
    uint32_t size;          /* bytes; 0 = query the staging capacity */
    uint32_t flags;         /* 0 */
    uint32_t reserved[3];
    uint64_t data_va;       /* root-owned source VA, or 0 when using struct-in bytes */
};
struct phxn_vcn_stage_fw_out {
    uint32_t status;
    uint32_t staged_bytes;
    uint64_t fw_addr;       /* PSP-returned firmware address, 0 when not submitted */
    uint64_t reserved;
};
static_assert(sizeof(struct phxn_vcn_stage_fw_in) == 40, "phxn_vcn_stage_fw_in is 40 B");
static_assert(sizeof(struct phxn_vcn_stage_fw_out) == 24, "phxn_vcn_stage_fw_out is 24 B");

#endif /* PHX_VCN_ABI_H */
