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
 * (5) maps into the connection's GPUVM context (the same vmid VCN_CTX answers), IOConnectMapMemory64 gives the CPU
 * map. VCN_SUBMIT is validated exactly like doSubmit: ib_va canonical, 4-byte aligned, covered by an EXEC map.
 *
 * Cross-references: docs/BUILD34-VIDEO-DECODE.md, the VCN 4.0.2 unified-queue register/plan data in
 * src/amd/phx_vcn40.h, and the ring packet encoders in src/phxbringup/PhxVcnQueue.h.
 */
#ifndef PHX_VCN_ABI_H
#define PHX_VCN_ABI_H

#include <stdint.h>

/* ---- capability negotiation (additive; the ABI 1.12 bits are untouched) ------------------------------------- */
#define PHXN_HELLO_F_VCN        (1u << 11)  /* request VCN decode in HELLO */
#define PHXN_INFO_VCN           (1u << 9)   /* VCN implemented and debug.phx_vcn_vt != 0 */
#define PHXN_VCN_ABI            1u          /* returned in phxn_info.reserved[3] when PHXN_INFO_VCN is set */

/* ---- selectors (additive) ------------------------------------------------------------------------------------ */
enum {
    PHXN_SEL_VCN_CTX         = 120,  /* struct in phxn_vcn_ctx_in (64) -> struct out phxn_vcn_ctx_out (64) */
    PHXN_SEL_VCN_CTX_RELEASE = 121,  /* scalar in [0] handle -> scalar out [0] status (alias of 120/op=2) */
    PHXN_SEL_VCN_SUBMIT      = 122,  /* struct in phxn_vcn_submit_in (32) -> struct out phxn_vcn_submit_out (24) */
    PHXN_SEL_VCN_WAIT        = 123,  /* struct in phxn_vcn_wait_in (16) -> struct out phxn_vcn_wait_out (16) */
    PHXN_SEL_VCN_STATS       = 124,  /* scalar in [0] handle -> struct out phxn_vcn_stats_out (48) */
    PHXN_SEL_VCN_STAGE_FW    = 125,  /* root only: stage/load vcn_4_0_2.bin into the PSP TMR (no phxdebug needed) */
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
#define PHXN_VCN_MAX_INFLIGHT     8u
#define PHXN_VCN_MAX_DIM          8192u

#define PHXN_VCN_F_GPUVM          (1u << 0)   /* required for an unprivileged caller */
#define PHXN_VCN_F_MC             (1u << 1)   /* debug-only linear mode: root AND phxdebug=1 */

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
    uint64_t arena_bytes;    /* bytes charged to this context (0: the client owns its BOs) */
    uint64_t arena_va;       /* base GPU VA of a kernel arena (unused: 0) */
    uint32_t doorbell_offset;/* diagnostic; 0 for an unprivileged caller */
    uint32_t power_state;    /* 1 = the VCN is powered */
    uint32_t status;         /* 0 = Ok, else a phx::Status value */
    uint32_t reserved;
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
    uint64_t reserved;
};
static_assert(sizeof(struct phxn_vcn_stats_out) == 48, "phxn_vcn_stats_out is 48 B");

/* VCN_CTX_RELEASE scalar status values mirror phx::Status (0 Ok, ...); the IOReturn maps it in one place. */

#endif /* PHX_VCN_ABI_H */
