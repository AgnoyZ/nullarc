/*
 * PhxNativeABI.h — the "N48N" user-client ABI (v1, selectors 0..8) as spoken by the Cobalt64 RADV Darwin
 * backend, for the Phoenix (Radeon 780M) bring-up kext.
 *
 * Layouts and selector numbers follow Cobalt64 src/navi48-bringup/src/Navi48NativeABI.h
 * (BSD-3-Clause, (c) 2026 the Navi48 project); the AMDGPU_* values are those of Linux/Mesa
 * include/drm-uapi/amdgpu_drm.h (MIT). Only what selectors 0..8 need is here.
 *
 * Transport: IOServiceOpen(PhxBringup, task, PHXN_UC_TYPE), IOConnectCallMethod(selector, ...).
 * Scalar counts and struct sizes are checked exactly. CPU map of a BO: IOConnectMapMemory64(memoryType = handle).
 */
#ifndef PHX_NATIVE_ABI_H
#define PHX_NATIVE_ABI_H

#include <stdint.h>
#include "../amd/phx_topology.h"

#define PHXN_UC_TYPE      0x4E34384Eu   /* 'N48N' */
#define PHXN_ABI_VERSION  1u
#define PHXN_ABI_MINOR    12u           /* minor the RADV build expects in Hello / info.reserved[2] */
#define PHXN_HELLO_F_MINOR (1u << 8)
#define PHXN_MAX_IBS      64u
#define PHXN_MAX_BOS      4096u         /* handles 1..4095 */
#define PHXN_MAX_CTX      64u           /* ids 1..64 */
#define PHXN_FENCE_SLOTS  16u
#define PHXN_WAIT_CAP_NS  2000000000ull
#define PHXN_SEQ_LAST     0xFFFFFFFFFFFFFFFFull
#define PHXN_VMID         8u

enum {
    PHXN_SEL_HELLO     = 0,
    PHXN_SEL_QUERYINFO = 1,
    PHXN_SEL_READREGS  = 2,
    PHXN_SEL_BOCREATE  = 3,
    PHXN_SEL_BOFREE    = 4,
    PHXN_SEL_GEMVA     = 5,
    PHXN_SEL_CTX       = 6,
    PHXN_SEL_SUBMIT    = 7,
    PHXN_SEL_WAITSEQ   = 8,
    PHXN_SEL_TOPOLOGY  = 30,
    PHXN_SEL_SURF_GPU_MARK = 22,   /* in: [0] IOSurface id [1] 1 pending, 0 ready -> out [0] the accelerator's answer (0 taken):
                                      WindowServer's composite marks, handed to PhxAccel's NMXAccel (nvSurfVram) */
    PHXN_SEL_SURF_SHARE = 23,      /* ABI 1.12 additive: a versioned struct in/out (phxn_surf_share) that shares one
                                      IOSurface plane's physical backing between two authorized clients (export /
                                      import / release) and fences a produced version through the pipeline
                                      (arm / ready / present / cancel). The capability is negotiated through
                                      PHXN_HELLO_F_SURFSHARE / PHXN_INFO_SURFSHARE; the selector number is reserved
                                      here, the struct is versioned, and ABI 1.12 itself is unchanged. */
    PHXN_SEL_BOIMPORTHOST = 21,    /* ABI 1.9: in [0] host VA [1] size [2] flags 0 [3] GPU VA 0 -> out [0] handle [1] size [2] 0 [3] bits */
    /* Phoenix-only debug selectors: root, and only with the boot-arg phxdebug=1. Exception (Item 268): selector
     * 114 op 1 (log-ring readout) is root-only WITHOUT phxdebug=1 and is compiled in every build (read-only). */
    PHXN_SEL_DBG_SMU   = 100,  /* in: [0] SMU 13.0.4 message id (allow-list) [1] argument   out: [0] response [1] argument register after */
    PHXN_SEL_DBG_PSP_RING = 101, /* in: [0] op (1 create KM ring, 2 destroy, 3 status) [1] VRAM byte offset (create)
                                    out: [0] C2PMSG_64 after [1] ring MC address [2] region was zero (create) [3] C2PMSG_67 (wptr) */
    PHXN_SEL_DBG_VRAM_READ = 102, /* in: [0] VRAM byte offset (dword-aligned) [1] dword count (1..256); struct out = count dwords,
                                     read through the BAR0 framebuffer aperture (read-only) */
    PHXN_SEL_DBG_PSP_SUBMIT = 103, /* in: [0] GPCOM cmd id (allow-list: FB_FW_RESERV_ADDR/EXT only)
                                      out: [0] resp.status [1] fence us [2] uresp dword0 [3] uresp dword1 */
    PHXN_SEL_DBG_FW_STAGE = 104,   /* in: [0] fw_buf byte offset (dword-aligned); struct in = bytes (<=4096).
                                      Copies the chunk into the VRAM fw_buf through BAR0 (no submit). */
    PHXN_SEL_DBG_PSP_LOADIPFW = 105, /* in: [0] fw_type [1] fw_buf byte offset [2] size; submits GFX_CMD_ID_LOAD_IP_FW
                                        out: [0] resp.status [1] fence us [2] resp fw_addr_lo [3] resp fw_addr_hi */
    PHXN_SEL_DBG_PSP_CTL = 106,    /* in: [0] op (1 SETUP_TMR, 2 AUTOLOAD_RLC) [1] arg (TMR size for op 1)
                                      out: [0] resp.status [1] fence us [2] resp dword@+8 [3] resp dword@+12 */
    PHXN_SEL_DBG_PSP_RAW = 107,    /* in: [0] cmd_id [1..6] six command-union dwords (at +28); submits it verbatim.
                                      out: [0] resp.status [1] fence us [2] resp dword@+8 [3] resp dword@+12
                                      For experimenting with SETUP_TMR / LOAD_TOC params. Addresses are built in
                                      userspace from phx-fb-mc-base and phx-fb-phys. */
    PHXN_SEL_DBG_WRITE_REG = 108,  /* in: [0] absolute dword register [1] value; writes MMIO. out[0] = readback.
                                      Ring/engine bring-up experimentation (root + phxdebug). */
    PHXN_SEL_DBG_VRAM_WRITE = 109, /* in: [0] VRAM byte offset (dword-aligned) [1] dword value; writes via BAR0. */
    PHXN_SEL_DBG_ADOPTQ = 112,     /* in: [0] ring VRAM off [1] ring dwords [2] wb VRAM off (wptr shadow at +16) [3] doorbell byte off [4] wptr [5] fence VRAM off | queue (0 compute, 1 gfx) */
    PHXN_SEL_DBG_CLAIM = 113,      /* in: [0] 1 = mark the GPU driven (nmxgpu-claimed) and re-run matching so PhxAccel starts. */
    PHXN_SEL_DBG_FAULT = 114,      /* in: [0] op. Read-only first-fault snapshot + in-kernel log-ring readout.
                                      op 0 (first-fault query; root AND phxdebug=1, dropped when PHX_DEBUG_SELECTORS=0):
                                      in: [0] 0; out: 16 scalar outputs:
                                      [0] magic 0x50484631 ('PHF1')
                                      [1] valid | reason<<8 | queue<<16 | stage<<24
                                          (reason: 1 hang stage 1, 2 stage 2, 3 stage 3, 4 wait timeout, 5 soft reset;
                                           queue: 0 compute, 1 gfx, 0xff none)
                                      [2] generation at capture  [3] oldest unfinished seq  [4] queue fence
                                      [5] hardware VMID          [6] pid (sign-extended)      [7] capture now ns
                                      [8] submit ns of seq       [9] resets | laterEvents<<32
                                      [10] head | tail<<32       [11] wptr | doneEnd<<32
                                      [12] GPUVM context          [13] GPUVM last seq for that VMID
                                      [14] proc_name[0..7]        [15] proc_name[8..15]
                                      All zero but the magic when valid == 0 (a healthy device). Never writes.
                                      op 1 (log ring, Item 268 additive op on the same selector):
                                      root-only (kIOClientPrivilegeAdministrator) and does NOT require phxdebug=1;
                                      compiled in even when PHX_DEBUG_SELECTORS == 0 (strictly read-only, bounded,
                                      allocation-free, no GPU hardware access). Non-root -> kIOReturnNotPrivileged.
                                      in: [0] 1 [1] from_seq (0 = oldest retained)
                                          [2] max entries (1..21, PHXN_LOG_RING_MAX_INLINE_ENTRIES);
                                          structureOutput = max * sizeof(phxn_log_entry) (192 B each)
                                      out: [0] magic 0x50484C31 ('PHL1') [1] last_seq [2] first_seq
                                           [3] retained count [4] capacity (64) [5] entries copied
                                      Read-only bounded snapshot of the 12 KiB in-kernel static log ring
                                      (64 x 192 B; entries are phxn_log_entry). Never writes, never allocates.
                                      A single call is capped at kMaxInlineEntries = 21 entries
                                      (21 * 192 = 4032 B <= 4096 B) because macOS IOKit switches
                                      structureOutput > 4096 B to an out-of-line structureOutputDescriptor,
                                      which op 1 rejects. Callers paginate with from_seq = last returned
                                      entry.seq + 1 (the CLI loops <=21-entry chunks to collect --max up to 64). */
    PHXN_SEL_DBG_SYSMEM = 111,     /* in: [0] op (1 alloc [1] bytes, 2 read [1] off, 3 write [1] off [2] val, 4 free)  out: [0] phys  [1] len/value */
    PHXN_SEL_DBG_DOORBELL = 110,   /* in: [0] doorbell BAR2 byte offset (8-aligned) [1] value lo [2] value hi; writes a 64-bit doorbell. */

    /* 128: in-kernel one-shot MES/KIQ/GART bring-up (Item #77, B-35 / KI-05). Additive on ABI 1.12 and NOT behind
     * phxdebug=1: root only, boot-latched, and the whole hardware sequence is the fixed one in core/ip/
     * mes11_bootstrap.cpp (the same one tools/phxctl/mesboot.c performs through selectors 102/108/109/110/112).
     *
     *   in:  [0] op      [1] flags (read only by op 1)
     *   out: op 0 LAYOUT  [0] mcBase [1] fbPhys [2] fbBytes [3] apertureBytes [4] tablePhys [5] defaultPhys
     *                     [6] tmrPhys [7] geometry-valid (1) / refused (0, kIOReturnUnsupported)
     *        op 1 BOOTSTRAP both queues programmed and adopted; out as op 3 after the run
     *        op 2 CLAIM  nmxgpu-claimed + matching re-run (once per boot; a retry answers success)
     *        op 3 STATUS [0] state (0 never, 1 running, 2 succeeded, 3 failed) [1] phase [2] register writes
     *                     [3] VRAM writes [4] doorbells [5] phx-startup bits [6] last MES fence [7] geometry-valid
     *
     * There is no address, offset, opcode, payload or geometry input anywhere: a caller cannot point this at
     * anything the kernel did not itself derive from the live framebuffer registers. Unknown ops and unknown flag
     * bits are kIOReturnBadArgument; a second bootstrap is kIOReturnExclusiveAccess (kIOReturnBusy while the first
     * is still running). */
    PHXN_SEL_BOOT_BRINGUP = 128,

    /* 129: bounded in-kernel PSP firmware staging (Item #77 Stage 2). Additive on ABI 1.12 and NOT behind
     * phxdebug=1: root only, boot-latched, with a fixed firmware table and no caller-supplied address,
     * offset, firmware type, opcode or path. It replaces bringup5.sh's selector 100/101/104/105/106/107 sequence.
     *
     *   in:  [0] op  [1] arg0  [2] arg1  (+ structure input bytes for STAGE_CHUNK only, 1..4096 bytes)
     *   out: [0] phase (0 idle, 1 busy, 2 tmr ready, 3 done, 4 failed latched)
     *        [1] loadedMask (bits 0..16 for the 17 fixed entries)
     *        [2] geometryValid  [3] lastStep  [4] lastError (phx::Status)
     *        [5] tocStagedBytes [6] loadedEntries [7] 0
     *
     *   op 1 STAGE_CHUNK: arg0 slot (0 = TOC, 1..17 = entry+1), arg1 relative offset,
     *                     structure input = <=4 KiB chunk; sequential coverage, bounds checked.
     *   op 2 PRELUDE:     pspDestroy -> pspCreate(0x1100000) -> pspLoadToc -> pspSetupTmr; arg0=arg1=0.
     *   op 3 LOAD_ENTRY:  arg0 entry index (0..16); one fixed LOAD_IP_FW; arg1=0.
     *   op 4 FINALIZE:    all 17 loaded -> AUTOLOAD_RLC -> SMU 0x3/0/0x2/0/0x16/1 -> 2 s delay; arg0=arg1=0.
     *   op 5 STATUS:      read-only snapshot; arg0=arg1=0.
     *
     * Unknown ops, non-zero unused args and malformed structure input are kIOReturnBadArgument. A geometry that is
     * not the proven layout is kIOReturnUnsupported with zero IO. A duplicate LOAD_ENTRY and every mutating op
     * after Done/Failed are kIOReturnExclusiveAccess with zero IO (kIOReturnBusy while a step is in progress). */
    PHXN_SEL_BOOT_FW_STAGE = 129,
};

/* Selector 128 ops and the only flag bit. Kept as #defines so PhxV2Tables.h and the CLI can share them without a
 * second enum. */
#define PHXN_BOOT_OP_LAYOUT     0u
#define PHXN_BOOT_OP_BOOTSTRAP  1u
#define PHXN_BOOT_OP_CLAIM      2u
#define PHXN_BOOT_OP_STATUS     3u
#define PHXN_BOOT_F_UNHALT_SDMA 0x1u   /* audited opt-in experiment: SDMA0 stays halted without it */
#define PHXN_BOOT_F_KNOWN       PHXN_BOOT_F_UNHALT_SDMA

/* Selector 129 ops (Item #77 Stage 2). */
#define PHXN_FWSTAGE_OP_STAGE_CHUNK 1u
#define PHXN_FWSTAGE_OP_PRELUDE     2u
#define PHXN_FWSTAGE_OP_LOAD_ENTRY  3u
#define PHXN_FWSTAGE_OP_FINALIZE    4u
#define PHXN_FWSTAGE_OP_STATUS      5u
#define PHXN_FWSTAGE_CHUNK_MAX      4096u
#define PHXN_FWSTAGE_TOC_BYTES      2304u
#define PHXN_FWSTAGE_ENTRY_COUNT    17u

/* GPU memory layout registers (MMHUB 3.0.1 segment 1 = 0x1A000): Linux mmhub_v3_0_1_get_fb_location / get_mc_fb_offset */
#define PHX_MMMC_VM_FB_LOCATION_BASE 0x1A8ECu
#define PHX_MMMC_VM_FB_LOCATION_TOP  0x1A8EDu
#define PHX_MMMC_VM_FB_OFFSET        0x1A8D7u

/* PSP 13.0.4 mailbox (MP0 segment 1 = 0x16000), Linux psp_v13_0.c */
#define PHX_PSP_C2PMSG_58 0x1607Au  /* SOS version */
#define PHX_PSP_C2PMSG_64 0x16080u  /* ring control command / status */
#define PHX_PSP_C2PMSG_67 0x16083u  /* KM ring write pointer */
#define PHX_PSP_C2PMSG_69 0x16085u  /* ring MC address low */
#define PHX_PSP_C2PMSG_70 0x16086u  /* ring MC address high */
#define PHX_PSP_C2PMSG_71 0x16087u  /* ring size */
#define PHX_PSP_C2PMSG_81 0x16091u  /* SOS sign of life */
#define PHX_PSP_RING_SIZE 0x1000u      /* value written to C2PMSG_71 (kPSPKMRingSize) */
#define PHX_PSP_RING_BUF_SIZE 0x4000u  /* bytes of VRAM zeroed for the ring (kPSPKMRingBufSize, 16 KiB) */
#define PHX_PSP_RING_TYPE_KM 2u

/* GPCOM command submission (Linux psp_cmd_submit_buf / psp_gfx_if.h, Cobalt64 psp_v14_0.cpp). The ring frame is
 * 64 B; the command buffer is 1 KiB; the PSP writes psp_gfx_resp back into the same cmd buffer at +864. */
#define PHX_PSP_GFX_FRAME_SIZE 64u
#define PHX_PSP_CMD_BUF_SIZE   0x400u  /* kPSPGfxCmdRespSize = 1024 */
#define PHX_PSP_GFX_RESP_OFFSET 864u   /* psp_gfx_resp within the cmd buffer; status at +0, uresp at +64 */
#define PHX_PSP_GFX_URESP_OFFSET (PHX_PSP_GFX_RESP_OFFSET + 64u)
#define PHX_PSP_CMD_HDR_CMD_ID_OFFSET 8u /* cmd_id dword within psp_gfx_cmd_resp header */
#define PHX_PSP_CMD_REL   0x4000u      /* cmd buffer VRAM offset relative to the ring (ring + 16 KiB) */
#define PHX_PSP_FENCE_REL 0x8000u      /* fence VRAM offset relative to the ring (ring + 32 KiB) */
/* Safe no-payload query commands (do not change GPU power state) used to validate the ring end to end. */
#define PHX_PSP_GFX_CMD_FB_FW_RESERV_ADDR     0x50u
#define PHX_PSP_GFX_CMD_FB_FW_RESERV_EXT_ADDR 0x51u
#define PHX_PSP_ERR_UNKNOWN_COMMAND 0x100u

/* GPCOM command ids (psp_gfx_if.h) and the command union offset within the 1 KiB cmd buffer. */
#define PHX_PSP_GFX_CMD_UNION_OFFSET 28u
#define PHX_PSP_GFX_CMD_SETUP_TMR    5u
#define PHX_PSP_GFX_CMD_LOAD_IP_FW   6u
#define PHX_PSP_GFX_CMD_AUTOLOAD_RLC 0x21u

/* Fixed VRAM regions for firmware bring-up (absolute byte offsets, all within the 256 MiB BAR0 aperture, clear
 * of the console framebuffer [0,0xFA0000) and the ring/cmd/fence region near 17 MiB).
 * TMR (Trusted Memory Region) the PSP copies firmware into; fw_buf where the CPU stages ucode for LOAD_IP_FW. */
#define PHX_VRAM_TMR_OFF    0x1400000ull   /* 20 MiB */
#define PHX_VRAM_TMR_CAP    0x1000000ull   /* up to 16 MiB */
#define PHX_VRAM_FWBUF_OFF  0x4000000ull   /* 64 MiB */
#define PHX_VRAM_FWBUF_SIZE 0x1000000ull   /* 16 MiB */

/* HDP flush (NBIF 7.7.0): NBIO base[2]=0xd20 + regBIF_BX0_REMAP_HDP_MEM_FLUSH_CNTL(0x12d) = dword 0xE4D; its value
 * is the BAR5 byte offset of the flush window (0x385c on this card). Writing 0 there drains the host data path. */
#define PHX_NBIO_REMAP_HDP_MEM_FLUSH_CNTL 0xE4Du
#define PHX_GFX_CTRL_CMD_ID_DESTROY_RINGS 0x00030000u
#define PHX_MBOX_TOS_MASK  0x8000FFFFu  /* response flag | status */
#define PHX_MBOX_TOS_READY 0x80000000u  /* response flag set, status 0 */

/* SMU 13.0.4 mailbox (Linux smu_v13_0_4_ppt.c: MP1_SMN_C2PMSG_66/82/90, MP1 segment 1 = 0x16000 here) */
#define PHX_SMU_MSG_REG  0x16282u
#define PHX_SMU_ARG_REG  0x16292u
#define PHX_SMU_RESP_REG 0x1629Au
/* PPSMC message ids (smu_v13_0_4_ppsmc.h) the debug selector accepts */
#define PHX_PPSMC_TestMessage          0x01u
#define PHX_PPSMC_GetPmfwVersion       0x02u
#define PHX_PPSMC_GetDriverIfVersion   0x03u
#define PHX_PPSMC_GetEnabledSmuFeatures 0x12u
#define PHX_PPSMC_AllowGfxOff          0x19u
#define PHX_PPSMC_DisallowGfxOff       0x1Au
#define PHX_PPSMC_EnableGfxImu         0x16u  /* smu_v13_0_4_ppsmc.h: power up GFX via the IMU (APU GFX bring-up) */
/* clocks (smu_v13_0_4_ppsmc.h; frequencies in MHz, as Linux's set_soft_freq_limited_range sends them) */
#define PHX_PPSMC_SetHardMinSocclkByFreq 0x13u
#define PHX_PPSMC_GetGfxclkFrequency   0x17u
#define PHX_PPSMC_GetFclkFrequency     0x18u
#define PHX_PPSMC_SetSoftMaxGfxClk     0x1Bu
#define PHX_PPSMC_SetHardMinGfxClk     0x1Cu
#define PHX_PPSMC_SetSoftMaxSocclkByFreq 0x1Du
#define PHX_PPSMC_SetSoftMaxFclkByFreq 0x1Eu
#define PHX_PPSMC_SetHardMinFclkByFreq 0x23u

/* n48n_info.flags */
#define PHXN_INFO_HUNG         (1u << 0)
#define PHXN_INFO_S1B_POSITIVE (1u << 1)
#define PHXN_INFO_NATIVE_BOOT  (1u << 2)
/* Item 265: the kernel latched deviceLost (hardware reset failed, the restarted ring never retired its liveness
 * probe, or the reset retry cap was hit). Additive: an older client ignores it; WAITSEQ/SUBMIT answer
 * kIOReturnAborted and the device needs a reload. */
#define PHXN_INFO_DEVICE_LOST  (1u << 3)
#define PHXN_INFO_SURFSHARE    (1u << 8)   /* PHXN_SEL_SURF_SHARE is implemented; info.reserved[3] carries its version */

/* ---- PHXN_SEL_SURF_SHARE (selector 23, version 1): cross-process surface backing + async version fence --------
 * The struct below is the whole wire contract. `status` is a phx::Status value (0 Ok, otherwise the core's enum);
 * no error string, no kernel pointer and no physical address is ever returned. `cookie` is an opaque,
 * device-epoch-bound token: possession alone is NOT authorization (the shell re-checks the calling task's
 * IOSurface reference on every import) — it only lets the registry find the shared entry and reject stale ones. */
#define PHXN_HELLO_F_SURFSHARE (1u << 9)   /* request the capability in Hello; also accepted together with MINOR */
/* Request/GRANT the refusal-liveness diagnostic.  This bit is the ONLY proof that reserved[3] on a reason=1
 * EXPORT refusal is a real live-entry count: an older kernel neither accepts the request nor returns the bit, so
 * a plugin line built against it carries live=0 only because the whole reserved block is zero.  Consumers must
 * keep liveness unknown unless this bit was granted by the same connection; live=0 alone is not proof. */
#define PHXN_HELLO_F_LIVEDIAG  (1u << 10)
#define PHXN_SURF_SHARE_VERSION 1u

enum {
    PHXN_SS_OP_EXPORT  = 1,   /* in: surfaceID, plane, layout, flags=PERM_* ; out: cookie, bo_handle, status */
    PHXN_SS_OP_IMPORT  = 2,   /* in: surfaceID, plane, cookie, flags=PERM_* ; out: bo_handle, offset/length, status */
    PHXN_SS_OP_RELEASE = 3,   /* in: bo_handle (free the client's Bo and its reference) */
    PHXN_SS_OP_ARM     = 4,   /* in: surfaceID, plane, seq (0 = the client's newest submission), status/state out */
    PHXN_SS_OP_READY   = 5,   /* in: surfaceID, plane, seq ; out: state */
    PHXN_SS_OP_PRESENT = 6,   /* reserved: REFUSED. Presented needs the display path's latch (not a user call) */
    PHXN_SS_OP_CANCEL  = 7,   /* in: surfaceID, plane, seq */
    PHXN_SS_OP_COMPOSITE = 8, /* in: surfaceID, plane, seq: this producer's version was consumed by the composite */
};

#define PHXN_SS_PERM_READ  (1u << 0)
#define PHXN_SS_PERM_WRITE (1u << 1)

/* Mirrors phx::mm::PixelFormat (the shell maps the IOSurface fourcc to one of these). */
enum {
    PHXN_SS_FMT_BGRA8   = 1,
    PHXN_SS_FMT_RGBA8   = 2,
    PHXN_SS_FMT_BGR10A2 = 3,
    PHXN_SS_FMT_P010    = 4,
    PHXN_SS_FMT_R8      = 5,
    PHXN_SS_FMT_RG8     = 6,
};

/* Mirrors phx::sched::SurfState. */
enum {
    PHXN_SS_STATE_NONE       = 0,
    PHXN_SS_STATE_PRODUCING  = 1,
    PHXN_SS_STATE_READY      = 2,
    PHXN_SS_STATE_COMPOSITED = 3,
    PHXN_SS_STATE_PRESENTED  = 4,
    PHXN_SS_STATE_FAILED     = 5,
};

struct phxn_surf_share {
    uint32_t version;      /* PHXN_SURF_SHARE_VERSION */
    uint32_t op;           /* PHXN_SS_OP_* */
    uint32_t surfaceID;
    uint32_t plane;        /* 0..15: the NVRMSurfShareEsc plane limit */
    uint32_t format;       /* PHXN_SS_FMT_* (export/import) */
    uint32_t width;
    uint32_t height;
    uint32_t pitch;        /* bytes per row */
    uint64_t offset;       /* within the IOSurface backing, 4 KiB aligned */
    uint64_t length;       /* >= pitch*height, 4 KiB aligned */
    uint64_t cookie;       /* out(export) / in(import) */
    uint64_t seq;          /* arm / ready / present / cancel */
    uint32_t bo_handle;    /* out: this client's Bo over the shared backing */
    uint32_t status;       /* out: phx::Status (0 = Ok) */
    uint32_t state;        /* out: PHXN_SS_STATE_* */
    uint32_t flags;        /* in: PHXN_SS_PERM_* on export/import */
    uint32_t reserved[4];  /* in: MUST be 0. out (refusals only): counts-only diagnostic —
                            *   ARM Busy: [0] reason (1 per-surface pending quota, 2 global record table),
                            *              [1] live version records, [2] in-flight versions for this key, [3] kSrSlots;
                            *   EXPORT NoResources: [0] reason (1 share entry, 2 share ref, 3 BoTable BO),
                            *              [1] occupancy of that bound, [2] its cap,
                            *              [3] (reason 1 only) of [1], how many entries are still live rather than
                            *                  revoked-but-unreleased; [1]-[3] is the stale-reference backlog.
                            *              [3] is 0 for reasons 2 and 3.
                            * Never a handle, address, cookie or content; the status code is unchanged. */
};
static_assert(sizeof(struct phxn_surf_share) == 96, "phxn_surf_share is 96 B");

/* BoCreate scalar out [3] */
#define PHXN_PLACED_CPU_MAPPABLE (1u << 0)
#define PHXN_PLACED_ZEROED       (1u << 1)
#define PHXN_PLACED_HI_POOL      (1u << 2)

#define PHXN_CS_HAS_FENCE (1u << 0)

/* amdgpu_drm.h values */
#define PHX_AMDGPU_GEM_DOMAIN_GTT  0x2u
#define PHX_AMDGPU_GEM_DOMAIN_VRAM 0x4u
#define PHX_AMDGPU_GEM_CREATE_CPU_ACCESS_REQUIRED (1u << 0)
#define PHX_AMDGPU_GEM_CREATE_NO_CPU_ACCESS       (1u << 1)
#define PHX_AMDGPU_GEM_CREATE_CP_MQD_GFX9         (1u << 8)
#define PHX_AMDGPU_GEM_CREATE_ENCRYPTED           (1u << 10)
#define PHX_AMDGPU_GEM_CREATE_PREEMPTIBLE         (1u << 11)
#define PHX_AMDGPU_VA_OP_MAP     1u
#define PHX_AMDGPU_VA_OP_UNMAP   2u
#define PHX_AMDGPU_VA_OP_CLEAR   3u
#define PHX_AMDGPU_VA_OP_REPLACE 4u
#define PHX_AMDGPU_VM_PAGE_READABLE   (1u << 0)
#define PHX_AMDGPU_VM_PAGE_WRITEABLE  (1u << 1)
#define PHX_AMDGPU_VM_PAGE_EXECUTABLE (1u << 3)
#define PHX_AMDGPU_VM_PAGE_PRT        (1u << 4)
#define PHX_AMDGPU_CTX_OP_ALLOC_CTX    1u
#define PHX_AMDGPU_CTX_OP_FREE_CTX     2u
#define PHX_AMDGPU_CTX_OP_QUERY_STATE2 4u
#define PHX_AMDGPU_HW_IP_GFX 0u
#define PHX_AMDGPU_HW_IP_COMPUTE 1u
#define PHX_AMDGPU_IB_FLAG_CE                     (1u << 0)
#define PHX_AMDGPU_IB_FLAG_PREAMBLE               (1u << 1)
#define PHX_AMDGPU_IB_FLAG_PREEMPT                (1u << 2)
#define PHX_AMDGPU_IB_FLAG_TC_WB_NOT_INVALIDATE   (1u << 3)
#define PHX_AMDGPU_IB_FLAG_RESET_GDS_MAX_WAVE_ID  (1u << 4)
#define PHX_AMDGPU_IB_FLAGS_SECURE                (1u << 5)
#define PHX_AMDGPU_IB_FLAG_EMIT_MEM_SYNC          (1u << 6)

struct phxn_gem_create_in { uint64_t bo_size, alignment, domains, domain_flags; };

struct phxn_gem_va {
    uint32_t handle, _pad, operation, flags;
    uint64_t va_address, offset_in_bo, map_size;
    uint64_t vm_timeline_point;
    uint32_t vm_timeline_syncobj_out, num_syncobj_handles;
    uint64_t input_fence_syncobj_handles;
};

struct phxn_ctx { uint32_t op, flags, ctx_id; int32_t priority; };

struct phxn_cs_ib { uint32_t _pad, flags; uint64_t va_start; uint32_t ib_bytes, ip_type, ip_instance, ring; };

struct phxn_cs_in {
    uint32_t abi, ctx_id, num_ibs, flags;
    uint32_t fence_handle, fence_offset;
    uint64_t reserved;
};

struct phxn_info {
    uint32_t abi_version, kext_build, flags, vmid;
    uint32_t gb_addr_config, gc_version, ring_size_dw, max_ibs;
    uint64_t vram_vis_total, vram_vis_free;
    uint64_t vram_hi_total, vram_hi_free;
    uint64_t gtt_cap, gtt_used, gtt_max_bo;
    uint64_t pt_cap, pt_used;
    uint64_t seq_emitted, seq_retired;
    uint64_t va_low_first, va_low_last;
    uint64_t va_high_first, va_high_last;
    uint32_t max_bos, fence_slots;
    uint32_t reserved[8];
};

/* One entry of the selector-114 op-1 log-ring readout (Item 268): 192 B, the same layout as the kernel's
 * core/phx_log_ring.h phx_log_ring_entry. */
struct phxn_log_entry {
    uint64_t seq;          /* 1-based monotonic sequence number */
    uint8_t  level;        /* 'E', 'I' or 'D' */
    uint8_t  reserved[7];  /* zero */
    char     text[176];    /* NUL-terminated, truncated to 175 characters */
};

/* Selector 114 op 1 single-call inline cap (Item 268): 21 * 192 = 4032 B <= 4096 B, macOS IOKit's inline
 * structureOutput limit. Larger structureOutput sizes switch to a structureOutputDescriptor, which op 1 rejects
 * with kIOReturnBadArgument, so a single call requests 1..21 entries and callers paginate via from_seq. */
#define PHXN_LOG_RING_MAX_INLINE_ENTRIES 21u
static_assert(PHXN_LOG_RING_MAX_INLINE_ENTRIES * sizeof(struct phxn_log_entry) <= 4096,
              "selector 114 op 1 inline structureOutput must stay within 4096 B");

static_assert(sizeof(struct phxn_gem_create_in) == 32, "gem_create_in is 32 B");
static_assert(sizeof(struct phxn_gem_va) == 64, "gem_va is 64 B");
static_assert(sizeof(struct phxn_ctx) == 16, "ctx is 16 B");
static_assert(sizeof(struct phxn_cs_ib) == 32, "cs_ib is 32 B");
static_assert(sizeof(struct phxn_cs_in) == 32, "cs_in is 32 B");
static_assert(sizeof(struct phxn_info) == 192, "info is 192 B");
static_assert(sizeof(struct phxn_log_entry) == 192, "log entry is 192 B");

/* The non-root VCN 4.0.2 decode ABI (Item #36 Milestone 2) is additive on 1.12: selectors 120..125, the
 * PHXN_HELLO_F_VCN / PHXN_INFO_VCN capability bits and the phxn_vcn_* wire structs. Kept in its own header so the
 * surface-share/RADV contract above is untouched; the sizes are static_asserted there as well. */
#include "PhxVcnABI.h"

#endif /* PHX_NATIVE_ABI_H */
