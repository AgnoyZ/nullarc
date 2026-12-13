// phx_hidpi_scanout.h: one rollback-capable DCN 3.1.4 transaction that turns an
// above-native HiDPI backing (2880x1800) into the panel raster (2560x1600) on
// HUBP0/DPP0/OTG0, and puts everything back if any step does not confirm.
//
// STATUS: offline, not verified on hardware. The decision entry (Session::applyMode) is
// what setDisplayMode consults; in production both gates are false and a scaled mode is
// refused before any register write:
//   kDcnScalerPathVerified        phxfb.cpp: DSCL plan/sequence has hardware acceptance.
//   Session::setScalerVerified()  this transaction has hardware acceptance.
//
// Order (Linux v6.17, MIT, AMD copyright; DSCL provenance in phx_hidpi_scaler.h, plan
// values in phx_hidpi_dml_panel.h):
//   preflight  the pipe scans the firmware surface in the native timing, no fault, idle;
//   snapshot   every register this file touches, plus VMID1's context words;
//   lock       OTG0 master update lock (verified on OTG_MASTER_UPDATE_LOCK and the HUBP
//              update-locked bit);
//   scaler     DPP0 DSCL from planScale (4-tap 1.16, panel's only scaled plan);
//   HUBP       source viewport, surface pitch, format (ARGB8888/2101010);
//   DLG/OTG    BLANK_OFFSET_0, DST_DIMENSIONS, DST_AFTER_SCALER, REF_FREQ_TO_PIX_FREQ,
//              OTG VSTARTUP/VUPDATE/VREADY -- all from the generated panel plan, and the
//              plan's htotal and REF_FREQ_TO_PIX_FREQ must match this panel and its
//              reference clock or the transaction refuses;
//   context    flat VM context for VMID1 + L1 TLB system aperture + HUBP surface address;
//   latch      the new address must appear as both programmed and earliest with the flip
//              bits clear, within the caller's time budget.
// Any failure ends in rollback(): address home first, wait for it to latch, and only
// then clear the context and restore every snapshot value. A failure to get home keeps
// the context and page table in place (kTxHomeFailed) so nothing is reclaimed underneath
// a pipe that might still read it.
//
// Deliberately not here:
//   * NOM/PREFETCH/TTU registers. Their fields are in the same DML plan but this
//     transaction does not model them, so a hardware attempt needs the full set generated
//     from the same plan first (docs/BUILD34-HIDPI.md). Missing fields refuse, never default.
//   * the backing itself: the caller pins the descriptor and supplies physical pages; this
//     file writes only the page table it is handed.
//   * the OTG timing: the panel timing never changes, so htotal/vtotal/sync words are read
//     and checked, never written.
//   * cross-process hand-off: #30 owns which backing a transaction may point at; this file
//     takes one already-bound backing and never resolves a "newest" frame itself. The
//     contract it consumes is in src/phxaccel/accel/phx_hidpi_backing.h.
//
// No IOKit, no allocation, no sleeping: MMIO, time and delay are function pointers, so the
// same code runs in the kext and against host test doubles.
#pragma once
#include <stdint.h>
#include "phx_hidpi_modes.h"
#include "phx_hidpi_scaler.h"
#include "phx_hidpi_dml_panel.h"
// The shared DCN 3.1.4 primitives -- register addresses, field masks, page-table encoding,
// slot VAs, the aperture rule -- are #30's and are NOT re-declared here (b8facd1). This file
// adds only what the scaled transaction needs: the DSCL/DLG/OTG half and the rollback.
#include "phx_dcn_zerocopy.h"
// The double-buffered hardware cursor BO shares each scanout slot's flat page table (top 32
// PTEs). Its placement/context predicates live in the cursor header so the transaction and the
// host tests use exactly the same rule.
#include "phx_dcn_cursor.h"

namespace phx {
namespace hidpi {
namespace scanout {

// The one copy of every shared DCN 3.1.4 constant, brought in by name so this header and the
// tests read `scanout::kRegHubpPrimLo` and `dcnzc::kRegHubpPrimLo` as the same object (a
// using-declaration of the same entity can never be ambiguous).
using phx::dcnzc::kAddressLimit;
using phx::dcnzc::kArgbRedBlue;
using phx::dcnzc::kDcnFormatArgb2101010;
using phx::dcnzc::kDcnFormatArgb8888;
using phx::dcnzc::kExtentMask;
using phx::dcnzc::kFirstVmid;
using phx::dcnzc::kFlip2UnsafeMask;
using phx::dcnzc::kFlipPending;
using phx::dcnzc::kFlipStereoMask;
using phx::dcnzc::kFlipUpdateLocked;
using phx::dcnzc::kFormatMask;
using phx::dcnzc::kHubpBlank;
using phx::dcnzc::kHubpNoOutstanding;
using phx::dcnzc::kHubpSegAllocErr;
using phx::dcnzc::kHubpSoftReset;
using phx::dcnzc::kHubpTimeoutStatus;
using phx::dcnzc::kHubpUnderflowStatus;
using phx::dcnzc::kHubpUnsafeCntl;
using phx::dcnzc::kHubpVtgSel;
using phx::dcnzc::kL1TlbEnableSysMode3;
using phx::dcnzc::kMaxPages;
using phx::dcnzc::kMaxScanoutPages;
using phx::dcnzc::kMinMmioBytes;
using phx::dcnzc::kMmhubInvLegacyL2L1Mask;
using phx::dcnzc::kMmhubL2PrivateInvBit;
using phx::dcnzc::kMmhubSeg1Base;
using phx::dcnzc::kOdmSinglePipeMask;
using phx::dcnzc::kOrientationMask;
using phx::dcnzc::kOtgEnabledMask;
using phx::dcnzc::kOtgLockReqStatus;
using phx::dcnzc::kOtgLockSelMask;
using phx::dcnzc::kPageBytes;
using phx::dcnzc::kPageTableBytes;
using phx::dcnzc::kPhysPageMask;
using phx::dcnzc::kPixelFormatBgra;
using phx::dcnzc::kPixelFormatL10r;
using phx::dcnzc::kPteLeafFlags;
using phx::dcnzc::kPteRootFlags;
using phx::dcnzc::kRedBlueMask;
using phx::dcnzc::kRegAgpBot;
using phx::dcnzc::kRegAgpTop;
using phx::dcnzc::kRegCnvcPixelFormat;
using phx::dcnzc::kRegFbBase;
using phx::dcnzc::kRegFbOffset;
using phx::dcnzc::kRegFbTop;
using phx::dcnzc::kRegHubpCntl;
using phx::dcnzc::kRegHubpEarliestHi;
using phx::dcnzc::kRegHubpEarliestLo;
using phx::dcnzc::kRegHubpFlipCtl;
using phx::dcnzc::kRegHubpFlipCtl2;
using phx::dcnzc::kRegHubpL1TlbCntl;
using phx::dcnzc::kRegHubpPitch;
using phx::dcnzc::kRegHubpPrimHi;
using phx::dcnzc::kRegHubpPrimLo;
using phx::dcnzc::kRegHubpReturnCtl;
using phx::dcnzc::kRegHubpSurfaceConfig;
using phx::dcnzc::kRegHubpSurfaceCtl;
using phx::dcnzc::kRegHubpSysAperHigh;
using phx::dcnzc::kRegHubpSysAperLow;
using phx::dcnzc::kRegHubpTilingConfig;
using phx::dcnzc::kRegHubpViewportDim;
using phx::dcnzc::kRegHubpViewportStart;
using phx::dcnzc::kRegHubpVmid0;
using phx::dcnzc::kRegMmhubInvEng16Ack;
using phx::dcnzc::kRegMmhubInvEng16Req;
using phx::dcnzc::kRegMmhubInvEng16Sem;
using phx::dcnzc::kRegMmhubL2ReservedCid2;
using phx::dcnzc::kRegOdmSelect;
using phx::dcnzc::kRegOtgControl;
using phx::dcnzc::kRegOtgFrameCount;
using phx::dcnzc::kRegOtgGlobalCtl2;
using phx::dcnzc::kRegOtgMasterLock;
using phx::dcnzc::kRegVmCtx0;
using phx::dcnzc::kRegVmFaultStatus;
using phx::dcnzc::kSlotCount;
using phx::dcnzc::kSlotVaBase;
using phx::dcnzc::kSlotVaStride;
using phx::dcnzc::kStrideMask;
using phx::dcnzc::kSwizzleMask;
using phx::dcnzc::kUnsafeSurfaceCtl;
using phx::dcnzc::kVmCtxStride;
using phx::dcnzc::dcnPixelFormatFor;
using phx::dcnzc::supportedDcnFormat;
using phx::dcnzc::slotVa;
using phx::dcnzc::validPhysPage;

using Aperture = phx::dcnzc::ApertureSnapshot;
using phx::dcnzc::slotVaClearOfApertures;
using phx::dcnzc::computeSystemApertureRegs;
// The transaction's own spelling of #30's L1 aperture words; it forwards, never re-implements.
inline void systemApertureWords(const Aperture &ap, uint32_t &low, uint32_t &high) {
    phx::dcnzc::computeSystemApertureRegs(ap, low, high);
}

// This transaction's own names for the shared shape, and the two encoders it calls.
inline constexpr uint32_t kContextFields = phx::dcnzc::kContextFieldCount;
inline constexpr uint32_t kVmCtxStrideWords = phx::dcnzc::kVmCtxStride;
inline constexpr uint32_t vmCtxReg(uint32_t vmid) { return phx::dcnzc::vmCtxBase(vmid); }
inline bool encodeRoot(uint64_t ptPhys, uint64_t &root) {
    return phx::dcnzc::encodeRootEntry(ptPhys, root);
}
inline bool encodeLeaf(uint64_t pagePhys, uint64_t &pte) {
    return phx::dcnzc::encodeLeafPte(pagePhys, pte);
}

// Registers only this (scaled) half touches: the DSCL block, the DLG/DST words, the OTG
// deadline words and the DCHUB timer. #30's set stops at the native flip.
enum : uint32_t {
    kRegBlankOffset0 = 0x03b04, kRegDstDimensions = 0x03b06,
    kRegDstAfterScaler = 0x03b07, kRegRefFreqToPixFreq = 0x03b1d,
    kRegDchubbubGlobalTimerCntl = 0x039e4,
    kRegOtgVstartup = 0x05046, kRegOtgVupdate = 0x05047, kRegOtgVready = 0x05048,
};

// L1 system aperture words and the slot-VA/aperture rule are #30's (see the using-declarations
// above); nothing is re-derived here.

// ---- the generated plans, keyed by kind and reference clock ----
enum PlanKind : uint8_t { kPlanNative, kPlanScaled };

// The only scaled geometry the generator produced; any other backing has no plan.
inline constexpr uint32_t kScaledBackingW = 2880, kScaledBackingH = 1800;

inline const PanelDmlVal *panelPlan(PlanKind kind, uint32_t refKhz) {
    if (kind == kPlanScaled) return refKhz == 12000 ? kPanelDmlScale2880_12M : kPanelDmlScale2880_24M;
    return refKhz == 12000 ? kPanelDmlNative12M : kPanelDmlNative24M;
}

// dcn314 display_rq_dlg_calc_314.c: ref_freq_to_pix_freq = refclk/pclk, truncated after
// scaling by 2^19 ("(unsigned int)(ref_freq_to_pix_freq * dml_pow(2, 19))"). A plan whose
// field differs from this for the panel's own clocks does not belong to this panel.
// hubbub31_get_dchub_ref_freq (dcn31_hubbub.c): the DCHUB reference is 24 MHz, halved when
// the global timer runs with REFDIV 2. A stopped timer is a Linux ASSERT and leaves 24 MHz.
inline uint32_t refKhzFromTimer(uint32_t timerCntl) {
    const uint32_t div = timerCntl & 0xfu, enable = (timerCntl >> 12) & 1u;
    return enable && div == 2u ? 12000u : 24000u;
}

inline uint32_t refFreqToPixFreq(uint64_t refKhz, uint64_t pixKhz) {
    if (!refKhz || !pixKhz) return 0;
    return static_cast<uint32_t>((refKhz << 19) / pixKhz);
}

struct DlgWords {
    uint32_t blankOffset0 = 0, dstDimensions = 0, dstAfterScaler = 0, refFreqToPix = 0;
    uint32_t otgVstartup = 0, otgVupdate = 0, otgVready = 0;
    uint32_t hTotal = 0;
};

// Build the deadline words from a plan. false: a needed field is absent or out of range
// (no defaults).
inline bool dlgWords(const PanelDmlVal *plan, DlgWords &w) {
    uint32_t hBlankEnd = 0, vBlankEnd = 0, perHtotal = 0, xAfter = 0, yAfter = 0;
    uint32_t refToPix = 0, vstartup = 0, vOff = 0, vWidth = 0, vready = 0;
    if (!panelDmlGet(plan, "dlg.refcyc_h_blank_end", &hBlankEnd) ||
        !panelDmlGet(plan, "dlg.dlg_vblank_end", &vBlankEnd) ||
        !panelDmlGet(plan, "dlg.refcyc_per_htotal", &perHtotal) ||
        !panelDmlGet(plan, "dlg.refcyc_x_after_scaler", &xAfter) ||
        !panelDmlGet(plan, "dlg.dst_y_after_scaler", &yAfter) ||
        !panelDmlGet(plan, "dlg.ref_freq_to_pix_freq", &refToPix) ||
        !panelDmlGet(plan, "dest.vstartup_start", &vstartup) ||
        !panelDmlGet(plan, "dest.vupdate_offset", &vOff) ||
        !panelDmlGet(plan, "dest.vupdate_width", &vWidth) ||
        !panelDmlGet(plan, "dest.vready_offset", &vready) ||
        !panelDmlGet(plan, "dest.htotal", &w.hTotal))
        return false;
    if (hBlankEnd > 0x1fff || vBlankEnd > 0x7fff || perHtotal > 0x1fffff || xAfter > 0x1fff ||
        yAfter > 0x7 || refToPix > 0x1fffff || vstartup > 0x3ff || vOff > 0xffff ||
        vWidth > 0x3ff || vready > 0xffff)
        return false;
    w.blankOffset0 = (hBlankEnd & 0x1fff) | ((vBlankEnd & 0x7fff) << 16);
    w.dstDimensions = perHtotal & 0x1fffff;
    w.dstAfterScaler = (xAfter & 0x1fff) | ((yAfter & 0x7) << 16);
    w.refFreqToPix = refToPix;
    w.otgVstartup = vstartup;
    w.otgVupdate = (vOff & 0xffff) | ((vWidth & 0x3ff) << 16);
    w.otgVready = vready & 0xffff;
    return true;
}

// ---- I/O and inputs ----
struct Timing {
    void (*delayUs)(void *ctx, uint32_t us) = nullptr;
    void *ctx = nullptr;
    uint32_t lockBudgetUs = 2000;    // OTG lock / context-ready polls are 10 us each
    uint32_t latchBudgetUs = 50000;  // a 120 Hz frame is 8333 us; five frames of margin
};

enum Tx : int {
    kTxOk = 0,
    kTxNotWired,        // production: no MMIO or no verified path
    kTxBadArgs,         // geometry/plan/page-table/clock inputs missing or mismatched
    kTxNoScaler,        // scaled mode without both gates
    kTxDppClock,        // DPPCLK not verified at the plan's rate
    kTxVram,            // backing does not fit the flat page table or pitch limits
    kTxPreflight,       // the pipe is not in a state this transaction may start from
    kTxMmio,            // a register access failed
    kTxLockTimeout,     // the OTG master update lock was not granted
    kTxLatency,         // the new address did not latch
    kTxHomeFailed,      // the old surface could not be restored: context kept, do not reclaim
    kTxRolledBack,      // failed; every touched register reads back its snapshot
    kTxRollbackFailed,  // failed and the rollback did not confirm
    kTxModeRestored,    // restoreNative put the firmware surface back
    kTxNoFreeSlot,      // a frame swap found every flat slot owned by someone else
};

enum Stage : int {
    kStageNone = 0, kStagePreflight, kStageSnapshot, kStageLock, kStageDpp, kStageScaler,
    kStageHubp, kStageDlg, kStageOtg, kStageContext, kStageAddress, kStageLatch, kStageHome,
    kStageRestore,
};

struct Result {
    Tx status = kTxNotWired;
    Stage stage = kStageNone;
    // The stage the transaction actually died at, captured before recover() moves `stage` to
    // kStageHome. First-failure diagnostics read this so the home/rollback step never hides
    // the real failure (see the #29 scaled handoff Fail* sysctls in phxfb.cpp).
    Stage failedStage = kStageNone;
    uint32_t failDetail = 0;       // stage-specific evidence: register words or a sub-step index
    // Exact evidence for a failed kStageRestore: the MMIO register (or VM-context word) that
    // refused, the word the restore wrote/expected, and the word it read back. Zero when the
    // failure was not a register mismatch (lock refusal, etc.). Published by phxfb.cpp so a
    // rollback failure is never again a blind "12 at stage 13".
    uint32_t failReg = 0, failExpected = 0, failGot = 0;
    bool started = false;          // a snapshot exists; rollback() is meaningful
    bool rolledBack = false;       // the failure was undone: registers are the snapshot's
    bool surfaceLatched = false;   // the new address confirmed on the pipe
    bool homeConfirmed = false;    // the previous address scans again
    bool registersRestored = false;
    bool contextReleased = false;  // only ever true after homeConfirmed
};

// Each flat slot owns its own page-table root. A frame that is still scanning must keep its
// root byte-for-byte until a newer frame's own latch or a confirmed HOME; writing a new frame
// into the live root corrupts the picture before the pipe has moved. The caller therefore hands
// over one table per slot, and the transaction selects one only after it has picked a free slot.
struct TableSlot {
    uint64_t *table = nullptr;   // kMaxPages uint64_t entries, page aligned
    uint64_t phys = 0;
};
struct TableSet {
    TableSlot slot[kSlotCount]{};
    uint32_t capacity = 0;
    bool ready() const {
        for (uint32_t i = 0; i < kSlotCount; ++i)
            if (!slot[i].table || !validPhysPage(slot[i].phys) || capacity < kMaxPages) return false;
        return true;
    }
};

// What the caller knows about the backing and the clock domain. One instance describes one
// generation: the physPage answers must stay stable while it is bound, and the caller keeps
// its own reference until the transaction reports that binding released.
struct Backing {
    bool present = false;
    uint32_t surfaceID = 0;
    uint32_t pixelFormat = 0;          // kPixelFormatBgra / kPixelFormatL10r
    uint32_t width = 0, height = 0;    // backing pixels
    uint32_t pitchBytes = 0;           // backing row pitch (mode model's pitch)
    // The four flat slots each own a GPU VA, a VMID and a PHYSICAL page-table root. swap()
    // assigns the free slot itself; the caller never supplies a single shared root, because
    // writing a new frame into the scanning root changes the picture before the latch.
    const TableSet *tables = nullptr;
    bool (*physPage)(void *ctx, uint32_t pageIndex, uint64_t &phys) = nullptr;
    void *physCtx = nullptr;
    // Optional reserved PTEs (the hardware cursor BO) mapped at the top of every slot's flat
    // table. The caller owns the array; fillPageTable() copies it synchronously. When present,
    // the VM context spans the whole table so the cursor fetch at cursorVaForSlot() translates.
    // Zero means a cursor-less transaction (the existing scaled path).
    const uint64_t *reservedPtes = nullptr;
    uint32_t reservedPageStart = 0;
    uint32_t reservedPageCount = 0;
};

inline constexpr uint32_t vmidForSlot(uint32_t slot) { return kFirstVmid + slot; }

struct DppClock {
    bool verified = false;
    uint32_t measuredKhz = 0;
};

// ---- DCCG clock readback (DCN 3.1.4) -------------------------------------------------------
// Session::execute refuses a scaled transaction unless the DISPCLK/DPPCLK domain is proven at or
// above the plan's DPPCLK. The register layout and the dentist divider are Phoenix's, copied
// verbatim from src/amd/phx_dcn314_clk.h (dcn31/dce_clk_mgr.c dentist_get_divider_from_did and
// dccg31_update_dpp_dto): VCO 2.4 GHz, x4 fixed-point divider, modulo/phase DTO.
//
// These registers live in the DCCG block (segment 0 of the DCN MMIO window), not in the DSCL
// segment, so they are read here rather than derived from a plan. Nothing here touches the SMU
// mailbox.
inline constexpr uint32_t kDccgVcoKhz = 2400000u;
inline constexpr uint32_t kRegDentistDispClkCntl = 0x00124u;  // DISPCLK_RDIVIDER [14:8], DPPCLK_WDIVIDER [30:24]
inline constexpr uint32_t kRegDppClk0DtoParam = 0x00159u;     // PHASE [7:0], MODULO [23:16]
inline constexpr uint32_t kRegDppClkDtoCtrl = 0x00176u;       // DPPCLK0_DTO_ENABLE [0]

// dentist_get_divider_from_did (dce_clk_mgr.c), same piecewise x4 fixed point as phx_dcn314_clk.h.
inline uint32_t dccgDivider(uint32_t did) {
    if (did < 0x08u) did = 0x08u;
    if (did > 0x7fu) did = 0x7fu;
    if (did < 0x40u) return 8u + (did - 0x08u);
    if (did < 0x60u) return 64u + 2u * (did - 0x40u);
    if (did < 0x7eu) return 128u + 4u * (did - 0x60u);
    return 248u + 264u * (did - 0x7eu);
}
inline uint32_t dccgDentistKhz(uint32_t vcoKhz, uint32_t did) {
    return static_cast<uint32_t>(static_cast<uint64_t>(vcoKhz) * 4u / dccgDivider(did));
}

// dccg31_update_dpp_dto: phase = ceil(modulo * req / ref), never above the programmed modulo.
inline uint32_t dccgDtoPhase(uint32_t refKhz, uint32_t reqKhz, uint32_t modulo) {
    if (!refKhz || !modulo) return 0;
    const uint32_t phase = static_cast<uint32_t>(
        (static_cast<uint64_t>(modulo) * reqKhz + refKhz - 1u) / refKhz);
    return phase > modulo ? modulo : phase;
}

// What the DCCG block actually says. `pipeDppKhz` is the effective DPP0 clock (global DPPCLK with
// the pipe's DTO applied); `verified` is false whenever the register contents cannot name a valid
// divider, so a caller never mistakes an unreadable block for a live clock.
struct DccgReadback {
    bool verified = false;
    uint32_t dentistRaw = 0, dtoCtrlRaw = 0, dtoParamRaw = 0;
    uint32_t dispDid = 0, dppDid = 0;
    uint32_t dispKhz = 0, globalDppKhz = 0, pipeDppKhz = 0;
    bool dtoBumped = false;   // the PHASE word was raised to reach the plan's DPPCLK
    DppClock dppClock() const { return DppClock{verified, pipeDppKhz}; }
};

// Read DISPCLK/DPPCLK/DTO and, when the plan needs more than the pipe's DTO currently gives but
// the global DPPCLK is high enough, raise only DPPCLK0_DTO_PARAM.PHASE to the plan's rate (the
// DTO register write Linux's dcn20_update_clocks_update_dpp_dto makes; no SMU mailbox). The
// written value is read back and the pipe clock recomputed from it, never assumed.
inline DccgReadback readDccgClock(const MmioOps &mmio, uint32_t targetPlanDppKhz, bool allowDtoBump) {
    DccgReadback c;
    if (!mmio.read || !mmio.read(mmio.ctx, kRegDentistDispClkCntl, c.dentistRaw) ||
        !mmio.read(mmio.ctx, kRegDppClkDtoCtrl, c.dtoCtrlRaw) ||
        !mmio.read(mmio.ctx, kRegDppClk0DtoParam, c.dtoParamRaw))
        return c;   // unreadable: verified == false
    uint32_t dispDid = (c.dentistRaw >> 8) & 0x7fu;
    uint32_t dppDid = (c.dentistRaw >> 24) & 0x7fu;
    if (dppDid < 0x08u || dppDid > 0x7fu) dppDid = dispDid;
    if (dppDid < 0x08u || dppDid > 0x7fu) return c;   // no valid divider: verified == false
    c.dispDid = dispDid;
    c.dppDid = dppDid;
    c.dispKhz = dccgDentistKhz(kDccgVcoKhz, dispDid);
    c.globalDppKhz = dccgDentistKhz(kDccgVcoKhz, dppDid);
    uint32_t modulo = (c.dtoParamRaw >> 16) & 0xffu;
    uint32_t phase = c.dtoParamRaw & 0xffu;
    const bool dtoOn = (c.dtoCtrlRaw & 1u) != 0u;
    c.pipeDppKhz = (dtoOn && modulo > 0u && phase > 0u)
        ? static_cast<uint32_t>(static_cast<uint64_t>(c.globalDppKhz) * phase / modulo)
        : c.globalDppKhz;
    // Only the DTO divides the global DPPCLK: if the pipe is short of the plan but the global is
    // already at or above it, the pipe's own PHASE word is what needs raising.
    if (dtoOn && modulo > 0u && c.globalDppKhz >= targetPlanDppKhz &&
        c.pipeDppKhz < targetPlanDppKhz && allowDtoBump) {
        uint32_t wantPhase = dccgDtoPhase(c.globalDppKhz, targetPlanDppKhz, modulo);
        if (wantPhase > modulo) wantPhase = modulo;
        if (wantPhase > phase && mmio.write) {
            const uint32_t bumped = (c.dtoParamRaw & ~0xffu) | wantPhase;
            uint32_t readback = 0;
            if (mmio.write(mmio.ctx, kRegDppClk0DtoParam, bumped) &&
                mmio.read(mmio.ctx, kRegDppClk0DtoParam, readback)) {
                c.dtoParamRaw = readback;
                c.dtoBumped = true;
                modulo = (readback >> 16) & 0xffu;
                phase = readback & 0xffu;
                c.pipeDppKhz = (dtoOn && modulo > 0u && phase > 0u)
                    ? static_cast<uint32_t>(static_cast<uint64_t>(c.globalDppKhz) * phase / modulo)
                    : c.globalDppKhz;
            }
        }
    }
    c.verified = true;
    return c;
}

struct PanelGeometry {
    uint32_t rasterW = 0, rasterH = 0, rowBytes = 0;
    uint32_t hTotal = 0, vTotal = 0;   // verified against the plan, never written
    uint32_t refKhz = 24000;
    uint64_t pixelClockHz = 0;
};

inline bool geometryValid(const PanelGeometry &g) {
    return g.rasterW && g.rasterH && g.rowBytes >= g.rasterW * 4u && (g.rowBytes & 3u) == 0 &&
           g.hTotal > g.rasterW && g.vTotal > g.rasterH && g.pixelClockHz &&
           (g.refKhz == 12000 || g.refKhz == 24000);
}

// Every register the transaction touches, so rollback is value-for-value.
inline constexpr uint32_t kTrackedRegs[] = {
    kRegHubpSurfaceConfig, kRegHubpTilingConfig, kRegHubpViewportStart, kRegHubpViewportDim,
    kRegHubpPitch, kRegHubpVmid0, kRegHubpPrimLo, kRegHubpPrimHi, kRegHubpSurfaceCtl,
    kRegHubpFlipCtl, kRegHubpFlipCtl2, kRegHubpSysAperLow, kRegHubpSysAperHigh,
    kRegHubpL1TlbCntl, kRegHubpReturnCtl, kRegCnvcPixelFormat, kRegBlankOffset0,
    kRegDstDimensions, kRegDstAfterScaler, kRegRefFreqToPixFreq, kRegOtgVstartup,
    kRegOtgVupdate, kRegOtgVready, kDcnSegment2 + kSclMode, kDcnSegment2 + kSclTapControl,
    kDcnSegment2 + kDsclControl, kDcnSegment2 + kDscl2TapControl, kDcnSegment2 + kRecoutStart,
    kDcnSegment2 + kRecoutSize, kDcnSegment2 + kMpcSize, kDcnSegment2 + kLbDataFormat,
    kDcnSegment2 + kLbMemoryCtrl, kDcnSegment2 + kSclBlackColor,
    kDcnSegment2 + kSclHorzFilterScaleRatio, kDcnSegment2 + kSclHorzFilterInit,
    kDcnSegment2 + kSclVertFilterScaleRatio, kDcnSegment2 + kSclVertFilterInit,
    kDcnSegment2 + kSclVertFilterInitBot, kDcnSegment2 + kDsclAutocal,
    // programScaler() also programs the chroma half (the *_C twins of the four luma filter
    // words). They are scan state exactly like the luma half, so a rollback that leaves them
    // at the scaled plan leaves the DSCL half-configured; track and restore them too.
    kDcnSegment2 + kSclHorzFilterScaleRatioC, kDcnSegment2 + kSclHorzFilterInitC,
    kDcnSegment2 + kSclVertFilterScaleRatioC, kDcnSegment2 + kSclVertFilterInitC,
    kDcnSegment2 + kSclVertFilterInitBotC,
};
inline constexpr uint32_t kTrackedCount = sizeof(kTrackedRegs) / sizeof(kTrackedRegs[0]);

// SURFACE_ADDRESS_HIGH (HUBPREQ0_DCSURF_PRIMARY_SURFACE_ADDRESS_HIGH) is [15:0] on DCN 3.1.4;
// [31:16] is a separate, non-address field that reads back hardware status the driver does not
// own. #30's zcAddress() masks it on every read and zcFlipTo() writes the address half only,
// and that path is live-verified on the 780M, so every address reconstruction and every
// high-half write here does the same.
inline constexpr uint32_t kSurfaceHiMask = 0xffffu;

// kStageLatch failDetail layout. A timeout there must name every word that disagreed -- that
// is exactly the evidence #29 needed and did not have. Bits:
//   [15:0]  HUBP_FLIP_CONTROL low half (pending / update-locked)
//   [19:16] VMID0[3:0] as read back
//   [20]    primLo == expected low word
//   [21]    (primHi & 0xffff) == expected high word
//   [22]    earliestLo == expected low word
//   [23]    (earliestHi & 0xffff) == expected high word
//   [24]    primHi upper [31:16] carried non-zero status bits
//   [25]    earliestHi upper [31:16] carried non-zero status bits
//   [26]    a register needed for the decode could not be read
inline constexpr uint32_t kLatchPrimLoMatch = 1u << 20;
inline constexpr uint32_t kLatchPrimHiMatch = 1u << 21;
inline constexpr uint32_t kLatchEarLoMatch = 1u << 22;
inline constexpr uint32_t kLatchEarHiMatch = 1u << 23;
inline constexpr uint32_t kLatchPrimHiUpper = 1u << 24;
inline constexpr uint32_t kLatchEarHiUpper = 1u << 25;
inline constexpr uint32_t kLatchReadFailed = 1u << 26;

// kTxRollbackFailed detail. The top bit marks a rollback diagnosis, so it can never be
// mistaken for a kStageLatch word. Bits [7:0] name the undo sub-step; [15:8] the index into
// kTrackedRegs when a register refused to read back; [16] a restore *write* (not readback)
// failed. Recorded into the result's failDetail so the #29 Fail* sysctls can say why a
// confirmed HOME still failed to restore. The offending register and the expected/got words
// travel in Result::failReg/failExpected/failGot so a rollback failure is never opaque.
inline constexpr uint32_t kRollbackFailMarker = 0x80000000u;
inline constexpr uint32_t kRollbackSubContext = 1u;
inline constexpr uint32_t kRollbackSubRegisters = 2u;
inline constexpr uint32_t kRollbackSubLock = 3u;      // the restore could not take the update lock
inline constexpr uint32_t kRollbackRegWriteFailed = 1u << 16;

// Registers that must NOT be written back after HOME is confirmed:
//  * the VMID/address pair belongs to the latch proof; rewriting it after waitLatched(home)
//    re-arms the pipe and invalidates the confirmation just obtained;
//  * the two flip-control words are hardware-owned status (pending, update-locked and other
//    transient bits) that never read back the snapshot byte-for-byte;
//  * SURFACE_CONTROL / TILING_CONFIG / RETURN_CONTROL are never written by this transaction,
//    so restoring them is a no-op that only risks clobbering a hardware status field.
inline constexpr bool restoreExcluded(uint32_t reg) {
    return reg == kRegHubpVmid0 || reg == kRegHubpPrimLo || reg == kRegHubpPrimHi ||
           reg == kRegHubpFlipCtl || reg == kRegHubpFlipCtl2 || reg == kRegHubpSurfaceCtl ||
           reg == kRegHubpTilingConfig || reg == kRegHubpReturnCtl;
}

// The fields each tracked register actually owns (dcn_3_1_4_sh_mask.h). The restore writes and
// proves only these, because a 32-bit word on DCN 3.1.4 can carry read-only hardware status
// next to the writable fields:
//   * SCL_MODE[12] (SCL_COEF_RAM_SELECT_CURRENT) and SCL_MODE[24] (SCL_COEF_RAM_SELECT_RD)
//     report which coefficient bank the DSCL is using; programScaler() flips the bank, so the
//     status can never read back the pre-scaled snapshot.
//   * LB_MEMORY_CTRL[30:24] (LB_NUM_PARTITIONS_C) is the partition count the hardware
//     computed, not the driver's LB_MAX_PARTITIONS.
//   * SURFACE_ADDRESS_HIGH[31:16] is non-address status (kSurfaceHiMask).
// Requiring the whole word back made every teardown restore fail kTxRollbackFailed on bits the
// driver never wrote -- the live "#29 12 at stage 13" failure after the 0x100 frame stream.
// A register not listed here is fully writable and fully verified.
inline constexpr uint32_t restoreMask(uint32_t reg) {
    switch (reg) {
    case kRegHubpSurfaceConfig:                     return 0x00000f7fu; // FORMAT|ROT|MIRROR|ALPHA
    case kRegHubpViewportStart:
    case kRegHubpViewportDim:                       return 0x3fff3fffu;
    case kRegHubpPitch:                             return 0x3fff3fffu; // PITCH|META_PITCH
    case kRegHubpSysAperLow:
    case kRegHubpSysAperHigh:                       return 0x3fffffffu;
    case kRegHubpL1TlbCntl:                         return 0x0000007fu;
    case kRegCnvcPixelFormat:                       return 0x000001ffu; // FORMAT|ALPHA_PLANE
    case kRegBlankOffset0:                          return 0x7fff1fffu;
    case kRegDstDimensions:                         return 0x001fffffu;
    case kRegDstAfterScaler:                        return 0x00071fffu;
    case kRegRefFreqToPixFreq:                      return 0x001fffffu;
    case kRegOtgVstartup:                           return 0x000003ffu;
    case kRegOtgVupdate:                            return 0x03ffffffu;
    case kRegOtgVready:                             return 0x0000ffffu;
    case kDcnSegment2 + kSclMode:                   return 0x00110107u; // no CURRENT/RD status
    case kDcnSegment2 + kSclTapControl:             return 0x00007777u;
    case kDcnSegment2 + kDsclControl:               return 0x00000001u;
    case kDcnSegment2 + kDscl2TapControl:           return 0x07110711u;
    case kDcnSegment2 + kRecoutStart:               return 0x1fff1fffu;
    case kDcnSegment2 + kRecoutSize:                return 0x3fff3fffu;
    case kDcnSegment2 + kMpcSize:                   return 0x3fff3fffu;
    case kDcnSegment2 + kLbDataFormat:              return 0x00000011u;
    case kDcnSegment2 + kLbMemoryCtrl:              return 0x007f3f03u; // no NUM_PARTITIONS_C
    case kDcnSegment2 + kSclBlackColor:             return 0xffffffffu;
    case kDcnSegment2 + kSclHorzFilterScaleRatio:
    case kDcnSegment2 + kSclHorzFilterScaleRatioC:
    case kDcnSegment2 + kSclVertFilterScaleRatio:
    case kDcnSegment2 + kSclVertFilterScaleRatioC:  return 0x07ffffffu;
    case kDcnSegment2 + kSclHorzFilterInit:
    case kDcnSegment2 + kSclHorzFilterInitC:
    case kDcnSegment2 + kSclVertFilterInit:
    case kDcnSegment2 + kSclVertFilterInitC:
    case kDcnSegment2 + kSclVertFilterInitBot:
    case kDcnSegment2 + kSclVertFilterInitBotC:     return 0x0fffffffu;
    case kDcnSegment2 + kDsclAutocal:               return 0x00003333u;
    default:                                        return 0xffffffffu;
    }
}

struct Snapshot {
    uint32_t value[kTrackedCount] = {};
    uint32_t context[kContextFields] = {};
    uint32_t vmid = 0;
    uint32_t slot = 0;                 // the slot currently scanning (owns its context)
    uint32_t apertureLow = 0, apertureHigh = 0, l1Tlb = 0;
    bool valid = false;
};

class Session {
public:
    void wire(const MmioOps &mmio, const Timing &timing) { fMmio = mmio; fTiming = timing; fWired = true; }
    void unwire() { fWired = false; fMmio = MmioOps{}; }
    bool wired() const { return fWired; }
    void setPanel(const PanelGeometry &g) { fPanel = g; }
    void setDppClock(const DppClock &d) { fDpp = d; }
    void setScalerVerified(bool verified) { fScalerVerified = verified; }
    // Hardware-cursor follow hook. Called while this session holds the OTG update lock:
    //   slot >= 0: HUBP was just moved to `slot`'s VMID/VA; (re)program the cursor for that VA.
    //   slot <  0: HUBP is about to leave our slots (HOME/rollback); disable the cursor first so
    //              a fetch can never be translated through a VMID that does not map its BO.
    // The callback returns true when a cursor is (still) enabled; the transaction ignores the
    // value -- the frame flip must not fail because of the cursor -- but the callback itself is
    // responsible for writing the disable bits on every failure path (fail-closed).
    using CursorProgramFn = bool (*)(void *ctx, int32_t slot);
    void setCursorProgram(CursorProgramFn fn, void *ctx) { fCursorProgram = fn; fCursorCtx = ctx; }
    bool scalerVerified() const { return fScalerVerified; }
    const PanelGeometry &panel() const { return fPanel; }
    const Snapshot &snapshot() const { return fSnap; }
    bool armed() const { return fSnap.valid; }

    // A deferred wake frame may keep scanning only this session's proven front.
    bool frontStillLatched() const {
        if (!armed() || !ownsContext(fSnap.vmid) || fSnap.vmid != vmidForSlot(fSnap.slot)) return false;
        for (uint32_t field = 0; field < kContextFields; ++field) {
            uint32_t value = 0;
            if (!mmioRead(vmCtxReg(fSnap.vmid) + field, value) ||
                value != fOwnedContext[fSnap.slot][field]) return false;
        }
        constexpr uint32_t match = kLatchPrimLoMatch | kLatchPrimHiMatch | kLatchEarLoMatch | kLatchEarHiMatch;
        const uint32_t detail = latchDetail(slotVa(fSnap.slot));
        return (detail & (match | kLatchReadFailed | kFlipPending | kFlipUpdateLocked)) == match &&
               ((detail >> 16) & 0xfu) == fSnap.vmid;
    }

    // setDisplayMode's decision entry. A non-scaled mode needs no transaction (the copy
    // path presents it); a scaled one is refused unless both gates are set.
    Result applyMode(const ModeEntry &mode, const Backing &backing) {
        Result r;
        if (!mode.scaled) { r.status = kTxOk; return r; }
        if (!fScalerVerified) { r.status = kTxNoScaler; return r; }
        if (!fWired) { r.status = kTxNotWired; return r; }
        return execute(mode, backing);
    }

    // Back to the firmware surface in the native timing; the same rollback, callable
    // without a failure. Safe when nothing was armed.
    Result restoreNative() {
        Result r;
        if (!fWired) { r.status = kTxNotWired; return r; }
        if (!fSnap.valid) { r.status = kTxOk; r.homeConfirmed = true; return r; }
        r = rollback();
        if (r.status == kTxOk) r.status = kTxModeRestored;
        return r;
    }

    // Steady state: another frame of the same geometry (a new memory slot, format, pitch or
    // generation) while a scaled mode already scans. It takes a free slot (own VMID + VA),
    // builds that slot's context and moves the address to it, so the flip latches like any
    // other. No snapshot, no scaler, no deadline rewrite. A failure restores the previous
    // address and slot; kTxNoFreeSlot when all four are busy (two live frames at most in the
    // producer's double-buffer, so this is a leak, not steady state).
    Result swap(const Backing &b) {
        Result r;
        if (!fScalerVerified) { r.status = kTxNoScaler; return r; }
        if (!fWired) { r.status = kTxNotWired; return r; }
        if (!fSnap.valid) { r.status = kTxBadArgs; return r; }
        if (!b.present || !b.width || !b.height || !b.pitchBytes || !b.tables || !b.physPage ||
            !b.tables->ready()) return fail(r, kTxBadArgs);
        const uint32_t pitchPixels = b.pitchBytes / 4u;
        if (pitchPixels < b.width || pitchPixels - 1u > kStrideMask || (b.pitchBytes & 3u))
            return fail(r, kTxBadArgs);
        uint32_t dcnFormat = 0;
        if (!dcnPixelFormatFor(b.pixelFormat, dcnFormat)) return fail(r, kTxBadArgs);
        const uint64_t footprint = static_cast<uint64_t>(b.pitchBytes) * b.height;
        const uint32_t pages = static_cast<uint32_t>((footprint + kPageBytes - 1ull) / kPageBytes);
        if (!pages || pages > kMaxPages) return fail(r, kTxVram);
        for (uint32_t i = 0; i < kSlotCount; ++i)
            if (b.tables->slot[i].phys > kAddressLimit - kPageTableBytes) return fail(r, kTxBadArgs);
        uint32_t priorLo = 0, priorHi = 0, priorVmid = 0;
        if (!mmioRead(kRegHubpPrimLo, priorLo) || !mmioRead(kRegHubpPrimHi, priorHi) ||
            !mmioRead(kRegHubpVmid0, priorVmid))
            return fail(r, kTxMmio);
        if ((priorVmid & 0xfu) != fSnap.vmid) return fail(r, kTxPreflight);

        Aperture ap;
        if (!readAperture(ap)) return fail(r, kTxPreflight);
        uint32_t slot = kSlotCount;
        for (uint32_t candidate = 0; candidate < kSlotCount; ++candidate) {
            if (candidate == fSnap.slot) continue;
            uint32_t owned[kContextFields] = {};
            bool free = true;
            for (uint32_t field = 0; field < kContextFields && free; ++field)
                free = mmioRead(vmCtxReg(vmidForSlot(candidate)) + field, owned[field]) && owned[field] == 0;
            if (free) { slot = candidate; break; }
        }
        if (slot >= kSlotCount) return fail(r, kTxNoFreeSlot);
        if (!slotVaClearOfApertures(slotVa(slot), static_cast<uint64_t>(kMaxPages) * kPageBytes, ap))
            return fail(r, kTxVram);
        // Only now, with a free slot chosen, fill THAT slot's root. The scanning slot's table
        // is never touched, so a latch timeout leaves the live frame's PTEs intact.
        if (!fillPageTable(b, b.tables->slot[slot], pages)) return fail(r, kTxBadArgs);

        // From the free-slot choice onward a candidate context/root may have been prepared.
        // Even if no register was written, the caller must not treat this as "untouched":
        // a partial MMIO failure can leave a half-programmed slot to retire later.
        // Capture the pre-swap bookkeeping before programContext() moves fSnap.vmid/context
        // to the candidate, so a failed swap can put the session back on the frame that was
        // scanning and retire the candidate.
        const Snapshot scanning = fSnap;
        const uint32_t scanningSlot = fSnap.slot;
        r.started = true;
        r.stage = kStageLock;
        if (!lock(true)) return fail(r, kTxLockTimeout);
        const uint32_t priorPitch = fSnap.value[indexOf(kRegHubpPitch)];
        const uint32_t priorSurfCfg = fSnap.value[indexOf(kRegHubpSurfaceConfig)];
        const uint32_t priorCnvc = fSnap.value[indexOf(kRegCnvcPixelFormat)];
        r.stage = kStageContext;
        const uint32_t ctxPages = phx::dcncur::cursorContextPages(b.reservedPageCount != 0, pages);
        bool ok = mmioWrite(kRegHubpSysAperLow, fSnap.apertureLow) &&
                  mmioWrite(kRegHubpSysAperHigh, fSnap.apertureHigh) &&
                  mmioWrite(kRegHubpL1TlbCntl, kL1TlbEnableSysMode3) &&
                  programContext(vmidForSlot(slot), slotVa(slot), ctxPages, b.tables->slot[slot].phys);
        r.stage = kStageAddress;
        ok = ok && peersIdle() &&
             mmioWrite(kRegHubpPitch, (pitchPixels - 1u) & kStrideMask) &&
             rmw(kRegHubpSurfaceConfig, kFormatMask | kOrientationMask, dcnFormat) &&
             rmw(kRegCnvcPixelFormat, kFormatMask, dcnFormat);
        // The cursor BO is translated through HUBP's VMID: disable it before the VMID/address
        // change and re-point it at the new slot inside the same OTG-locked window, so no fetch
        // can ever see a VA that the new context does not map.
        if (ok && fCursorProgram) (void)fCursorProgram(fCursorCtx, -1);
        ok = ok &&
             mmioWrite(kRegHubpVmid0, (priorVmid & ~0xfu) | vmidForSlot(slot)) &&
             mmioWrite(kRegHubpPrimHi, static_cast<uint32_t>(slotVa(slot) >> 32) & kSurfaceHiMask) &&
             mmioWrite(kRegHubpPrimLo, static_cast<uint32_t>(slotVa(slot)));
        if (ok && fCursorProgram) (void)fCursorProgram(fCursorCtx, static_cast<int32_t>(slot));
        (void)lock(false);
        if (!ok) {
            const bool locked = lock(true);
            // The VMID may already have been written even when the new address write failed.
            // Verify every register we touched, including the VMID of the frame that was
            // scanning before this swap. Then take the address pair home and prove the old
            // frame really latches again: a readback alone cannot tell whether HUBP is still
            // scanning the candidate table.
            // A partial write may have reached HUBP. Only a confirmed HOME lets the caller
            // reclaim either root; clearing a still-scanned context here would make the
            // failed candidate look safe while the pipe can still read it.
            uint32_t rv = 0, lo = 0, hi = 0;
            const bool restored = locked &&
                restoreAddressPair(priorVmid, priorHi, priorLo) &&
                restoreSwapRegs(priorPitch, priorSurfCfg, priorCnvc) &&
                mmioRead(kRegHubpVmid0, rv) && mmioRead(kRegHubpPrimLo, lo) &&
                mmioRead(kRegHubpPrimHi, hi) && (rv & 0xfu) == (priorVmid & 0xfu) &&
                lo == priorLo && (hi & kSurfaceHiMask) == (priorHi & kSurfaceHiMask);
            // Release only a lock this transaction actually confirmed: when another owner
            // already held the OTG lock, lock(true) refused and an unlock here would clear
            // someone else's lock. Once acquired, every path out makes a bounded release.
            const bool released = locked ? lock(false) : false;
            const bool latchedHome = restored && released &&
                waitLatched(priorVmid & 0xfu,
                            (static_cast<uint64_t>(priorHi & kSurfaceHiMask) << 32) | priorLo);
            if (!restored || !released || !latchedHome) {
                r.status = kTxHomeFailed;
                return r;
            }
            fSnap = scanning;
            fSnap.vmid = priorVmid & 0xfu;
            r.homeConfirmed = true;
            r.registersRestored = true;
            r.contextReleased = clearContextIfOwned(vmidForSlot(slot));
            r.status = kTxMmio;
            return r;
        }
        r.stage = kStageLatch;
        if (!waitLatched(vmidForSlot(slot), slotVa(slot))) {
            r.stage = kStageHome;
            if (!lock(true)) { r.status = kTxHomeFailed; return r; }
            // Put the address back on the frame that scanned before this swap. `priorVmid` is
            // that frame: programContext() moved fSnap.vmid to the candidate, so taking
            // fSnap.vmid here would pair the OLD address with the CANDIDATE's page table.
            const uint32_t homeVmid = priorVmid & 0xfu;
            const bool wrote = mmioWrite(kRegHubpVmid0, (priorVmid & ~0xfu) | homeVmid) &&
                               mmioWrite(kRegHubpPrimHi, priorHi & kSurfaceHiMask) &&
                               mmioWrite(kRegHubpPrimLo, priorLo);
            // Release once, then prove the old frame latched. Only after the unlocked latch
            // may the remaining swap registers be rewritten; re-arming under the lock first
            // would risk reporting HOME on a half-restored address.
            const bool released = lock(false);
            bool home = wrote && released &&
                waitLatched(homeVmid, (static_cast<uint64_t>(priorHi & kSurfaceHiMask) << 32) | priorLo);
            // Re-read the whole swap set after the address settles: VMID must still be the
            // old frame's, not a value left behind by programContext() for the candidate.
            home = home && restoreSwapRegs(priorPitch, priorSurfCfg, priorCnvc);
            if (!home) { r.status = kTxHomeFailed; return r; }
            // Home is the pre-swap frame again. Restore the session bookkeeping before
            // retiring the candidate: clearContextIfOwned() refuses fSnap.vmid by design, so
            // leaving fSnap.vmid on the candidate would leak its context.
            fSnap = scanning;
            (void)clearContextIfOwned(vmidForSlot(slot));
            r.homeConfirmed = true;
            r.status = kTxLatency;
            return r;
        }
        // The frame latched. The old slot's context is no longer scanned, so it goes back to
        // the pool; the old frame's memory is the producer's to reclaim after this returns.
        if (slot != scanningSlot) (void)clearContextIfOwned(vmidForSlot(scanningSlot));
        fSnap.vmid = vmidForSlot(slot);
        fSnap.slot = slot;
        r.surfaceLatched = true;
        r.status = kTxOk;
        return r;
    }

    bool mmioRead(uint32_t reg, uint32_t &v) const {
        return fMmio.read && fMmio.read(fMmio.ctx, reg, v);
    }
    bool mmioWrite(uint32_t reg, uint32_t v) const {
        return fMmio.write && fMmio.write(fMmio.ctx, reg, v);
    }

private:
    bool rmw(uint32_t reg, uint32_t clear, uint32_t set) const {
        uint32_t old = 0;
        if (!mmioRead(reg, old)) return false;
        return mmioWrite(reg, (old & ~clear) | set);
    }

    // Pipe 0 is scanning: its flip must be quiet and the other HUBPs must not be driving an
    // OTG (2334d73 hubpPeersIdle checks pipes 1..3, never the active one). Called outside
    // the update lock; while it is held the update-locked bit is legitimately set, so the
    // address stage uses peersIdle() alone.
    bool flipQuiet() const {
        uint32_t flip = 0;
        if (!mmioRead(kRegHubpFlipCtl, flip)) return false;
        return (flip & (kFlipPending | kFlipUpdateLocked)) == 0;
    }

    bool peersIdle() const {
        for (uint32_t pipe = 1; pipe < 4; ++pipe) {
            uint32_t otg = 0;
            if (!mmioRead(kRegOtgControl + pipe * 0x80, otg) || (otg & kOtgEnabledMask)) return false;
        }
        return true;
    }

    bool idle() const { return flipQuiet() && peersIdle(); }

    bool lock(bool want) const {
        if (want) {
            uint32_t state = 0, flip = 0;
            if (!mmioRead(kRegOtgMasterLock, state) || !mmioRead(kRegHubpFlipCtl, flip)) return false;
            if ((state & kOtgLockReqStatus) || (flip & kFlipUpdateLocked)) return false;
        }
        if (!mmioWrite(kRegOtgMasterLock, want ? 1u : 0u)) return false;
        const uint32_t polls = fTiming.lockBudgetUs / 10u + 1u;
        for (uint32_t spun = 0; spun < polls; ++spun) {
            uint32_t state = 0, flip = 0;
            if (!mmioRead(kRegOtgMasterLock, state) || !mmioRead(kRegHubpFlipCtl, flip)) return false;
            const bool reg = (state & kOtgLockReqStatus) == (want ? kOtgLockReqStatus : 0u);
            const bool hubp = bool(flip & kFlipUpdateLocked) == want;
            if (reg && hubp) return true;
            if (fTiming.delayUs) fTiming.delayUs(fTiming.ctx, 10);
        }
        if (want) (void)mmioWrite(kRegOtgMasterLock, 0u);
        return false;
    }

    bool waitLatched(uint32_t vmid, uint64_t address) const {
        const uint32_t low = static_cast<uint32_t>(address);
        const uint32_t high = static_cast<uint32_t>(address >> 32) & kSurfaceHiMask;
        for (uint32_t spent = 0; spent <= fTiming.latchBudgetUs; spent += 100) {
            uint32_t flip = 0, vmidReg = 0, primLo = 0, primHi = 0, earliestLo = 0, earliestHi = 0;
            if (!mmioRead(kRegHubpFlipCtl, flip) || !mmioRead(kRegHubpVmid0, vmidReg) ||
                !mmioRead(kRegHubpPrimLo, primLo) || !mmioRead(kRegHubpPrimHi, primHi) ||
                !mmioRead(kRegHubpEarliestLo, earliestLo) || !mmioRead(kRegHubpEarliestHi, earliestHi))
                return false;
            // Compare only the address half of SURFACE_ADDRESS_HIGH. Its [31:16] bits are
            // hardware status on the 780M (observed 0x80000100 for the 0x100 address half), so
            // an unmasked compare can never succeed for the slot VA, exactly #29's timeout.
            if (!(flip & (kFlipPending | kFlipUpdateLocked)) && (vmidReg & 0xfu) == vmid &&
                primLo == low && (primHi & kSurfaceHiMask) == high &&
                earliestLo == low && (earliestHi & kSurfaceHiMask) == high)
                return true;
            if (fTiming.delayUs) fTiming.delayUs(fTiming.ctx, 100);
        }
        return false;
    }

    // Freeze the pipe's view of the address that never latched. Every field the latch proof
    // tests is reported separately, including whether the high words carried the non-address
    // upper bits the mask exists for, so a future timeout cannot be a single opaque number.
    uint32_t latchDetail(uint64_t address) const {
        uint32_t fl = 0, vm = 0, primLo = 0, primHi = 0, earLo = 0, earHi = 0;
        if (!mmioRead(kRegHubpFlipCtl, fl) || !mmioRead(kRegHubpVmid0, vm) ||
            !mmioRead(kRegHubpPrimLo, primLo) || !mmioRead(kRegHubpPrimHi, primHi) ||
            !mmioRead(kRegHubpEarliestLo, earLo) || !mmioRead(kRegHubpEarliestHi, earHi))
            return kLatchReadFailed;
        const uint32_t wantLo = static_cast<uint32_t>(address);
        const uint32_t wantHi = static_cast<uint32_t>(address >> 32) & kSurfaceHiMask;
        uint32_t d = (fl & 0xffffu) | ((vm & 0xfu) << 16);
        if (primLo == wantLo) d |= kLatchPrimLoMatch;
        if ((primHi & kSurfaceHiMask) == wantHi) d |= kLatchPrimHiMatch;
        if (earLo == wantLo) d |= kLatchEarLoMatch;
        if ((earHi & kSurfaceHiMask) == wantHi) d |= kLatchEarHiMatch;
        if (primHi & ~kSurfaceHiMask) d |= kLatchPrimHiUpper;
        if (earHi & ~kSurfaceHiMask) d |= kLatchEarHiUpper;
        return d;
    }

    bool flushTlb(uint32_t vmid, uint32_t *failReg = nullptr, uint32_t *expected = nullptr,
                  uint32_t *got = nullptr) const {
        if (vmid < kFirstVmid || vmid >= kFirstVmid + kSlotCount) return false;
        bool sem = false;
        for (uint32_t spun = 0; spun < 200 && !sem; ++spun) {
            uint32_t s = 0;
            if (!mmioRead(kRegMmhubInvEng16Sem, s)) {
                if (failReg) *failReg = kRegMmhubInvEng16Sem;
                return false;
            }
            if (s & 1u) sem = true;
            else if (fTiming.delayUs) fTiming.delayUs(fTiming.ctx, 5);
        }
        if (!sem) {
            if (failReg) *failReg = kRegMmhubInvEng16Sem;
            if (expected) *expected = 1u;
            return false;
        }
        const uint32_t mask = 1u << (vmid & 0xfu);
        bool acked = false;
        if (mmioWrite(kRegMmhubInvEng16Req, kMmhubInvLegacyL2L1Mask | mask)) {
            for (uint32_t spun = 0; spun < 500 && !acked; ++spun) {
                uint32_t ack = 0;
                if (!mmioRead(kRegMmhubInvEng16Ack, ack)) break;
                if (ack & mask) acked = true;
                else if (fTiming.delayUs) fTiming.delayUs(fTiming.ctx, 2);
            }
        }
        (void)mmioWrite(kRegMmhubInvEng16Sem, 0u);
        if (!acked) {
            uint32_t ack = 0;
            if (failReg) *failReg = kRegMmhubInvEng16Ack;
            if (expected) *expected = mask;
            if (got) *got = mmioRead(kRegMmhubInvEng16Ack, ack) ? ack : 0u;
            return false;
        }
        uint32_t cid2 = 0;
        if (!mmioRead(kRegMmhubL2ReservedCid2, cid2)) {
            if (failReg) *failReg = kRegMmhubL2ReservedCid2;
            return false;
        }
        if (!mmioWrite(kRegMmhubL2ReservedCid2, cid2 | kMmhubL2PrivateInvBit)) {
            if (failReg) *failReg = kRegMmhubL2ReservedCid2;
            if (expected) *expected = cid2 | kMmhubL2PrivateInvBit;
            if (got) *got = cid2;
            return false;
        }
        return true;
    }

    // Clear a context this session programmed. The optional out-params name the first MMIO
    // word that refused (the VM-context word, or the MMIOHUb invalidation ACK word) and the
    // expected/got words, so a failed kStageRestore can say exactly which one it was.
    bool clearContext(uint32_t vmid, uint32_t *failReg = nullptr, uint32_t *expected = nullptr,
                      uint32_t *got = nullptr) {
        if (failReg) *failReg = 0;
        const uint32_t base = vmCtxReg(vmid);
        for (uint32_t field = 0; field < kContextFields; ++field) {
            if (!mmioWrite(base + field, 0u)) {
                if (failReg) *failReg = base + field;
                if (expected) *expected = 0u;
                return false;
            }
        }
        for (uint32_t field = 0; field < kContextFields; ++field) {
            uint32_t v = 0;
            if (!mmioRead(base + field, v) || v != 0) {
                if (failReg) *failReg = base + field;
                if (expected) *expected = 0u;
                if (got) *got = v;
                return false;
            }
        }
        if (!flushTlb(vmid, failReg, expected, got)) return false;
        disown(vmid);
        return true;
    }

    // failStep (when supplied) names the 1..7 sub-step that refused, so a failed scaled
    // transaction can report exactly where the VM context programming stopped instead of only
    // naming kStageContext.
    bool programContext(uint32_t vmid, uint64_t va, uint32_t pageCount, uint64_t ptPhys,
                        uint32_t *failStep = nullptr) {
        const auto step = [failStep](uint32_t s) { if (failStep) *failStep = s; };
        uint64_t root = 0;
        if (!encodeRoot(ptPhys, root) || !pageCount || pageCount > kMaxPages) { step(1); return false; }
        const uint64_t firstPage = va / kPageBytes, lastPage = firstPage + pageCount - 1u;
        const uint32_t base = vmCtxReg(vmid);
        const uint32_t expect[kContextFields] = {
            0, static_cast<uint32_t>(root >> 32), static_cast<uint32_t>(root),
            static_cast<uint32_t>(firstPage >> 32), static_cast<uint32_t>(firstPage),
            static_cast<uint32_t>(lastPage >> 32), static_cast<uint32_t>(lastPage)};
        for (uint32_t field = 0; field < kContextFields; ++field) {
            uint32_t v = 0;
            if (!mmioRead(base + field, v) || v != 0) { step(2); return false; }   // someone else's context
        }
        // Page range, then the root last so the pipe never sees a partial table. Until the
        // root is written the context must still read as unowned (root word stays 0), which
        // is the state 2334d73's contextMatchesOwnedState checks.
        if (!mmioWrite(base + 3, expect[3]) || !mmioWrite(base + 4, expect[4]) ||
            !mmioWrite(base + 5, expect[5]) || !mmioWrite(base + 6, expect[6]) ||
            !mmioWrite(base + 0, expect[0]) || !mmioWrite(base + 1, expect[1])) {
            step(3);
            return false;
        }
        for (uint32_t field = 0; field < kContextFields; ++field) {
            uint32_t v = 0;
            if (!mmioRead(base + field, v)) { step(4); return false; }
            if (field == 2 ? v != 0 : v != expect[field]) { step(4); return false; }
        }
        if (!mmioWrite(base + 2, expect[2])) { step(5); return false; }
        // The root word is committed: from this instant the slot holds a context this session
        // programmed. Record ownership before verifying, so a failure in the poll or the TLB
        // flush below is released by rollback() instead of leaking a live context (and so a
        // foreign context that refused at step 2 is never mistaken for ours).
        if (vmid >= kFirstVmid && vmid < kFirstVmid + kSlotCount) {
            const uint32_t slot = vmid - kFirstVmid;
            for (uint32_t field = 0; field < kContextFields; ++field)
                fOwnedContext[slot][field] = expect[field];
            fOwned[slot] = true;
        }
        const uint32_t polls = fTiming.lockBudgetUs / 10u + 1u;
        for (uint32_t spun = 0; spun < polls; ++spun) {
            uint32_t ready = 0;
            if (!mmioRead(base + 2, ready)) { step(6); return false; }
            if (ready == expect[2]) {
                for (uint32_t field = 0; field < kContextFields; ++field) {
                    uint32_t v = 0;
                    if (!mmioRead(base + field, v) || v != expect[field]) { step(6); return false; }
                }
                if (!flushTlb(vmid)) { step(7); return false; }
                for (uint32_t field = 0; field < kContextFields; ++field)
                    fSnap.context[field] = expect[field];
                fSnap.vmid = vmid;
                return true;
            }
            if (fTiming.delayUs) fTiming.delayUs(fTiming.ctx, 10);
        }
        step(6);   // the root never read back ready inside the budget
        return false;
    }

    bool takeSnapshot(uint32_t vmid) {
        for (uint32_t i = 0; i < kTrackedCount; ++i)
            if (!mmioRead(kTrackedRegs[i], fSnap.value[i])) return false;
        for (uint32_t field = 0; field < kContextFields; ++field)
            if (!mmioRead(vmCtxReg(vmid) + field, fSnap.context[field])) return false;
        fSnap.vmid = vmid;
        fSnap.slot = vmid >= kFirstVmid ? vmid - kFirstVmid : 0;   // the slot that was scanning
        fSnap.valid = false;   // only true once the transaction has started
        return true;
    }

    // Undo the non-address registers a failed swap touched, and verify each readback. The
    // address is handled by the caller because it must go home first. A failed readback is
    // reported, not ignored: the caller then refuses the frame rather than trust the pipe.
    // Restore ONLY the non-address swap registers after HOME has been confirmed. VMID and
    // PrimHi/PrimLo are the address pair: they belong to the latch proof, not to this
    // helper. Rewriting them after waitLatched() succeeded re-arms the pipe and invalidates
    // the very confirmation this path just obtained.
    bool restoreSwapRegs(uint32_t pitch, uint32_t surfCfg, uint32_t cnvc) const {
        const uint32_t regs[3] = {kRegHubpPitch, kRegHubpSurfaceConfig, kRegCnvcPixelFormat};
        const uint32_t vals[3] = {pitch, surfCfg, cnvc};
        for (uint32_t i = 0; i < 3; ++i)
            if (!mmioWrite(regs[i], vals[i] & restoreMask(regs[i]))) return false;
        for (uint32_t i = 0; i < 3; ++i) {
            const uint32_t mask = restoreMask(regs[i]);
            uint32_t v = 0;
            if (!mmioRead(regs[i], v) || (v & mask) != (vals[i] & mask)) return false;
        }
        return true;
    }

    // The partial-write path has not latched HOME yet: VMID and address must be written and
    // read back here as one pair before the latch proof. No caller may use this after a
    // successful waitLatched().
    bool restoreAddressPair(uint32_t vmid, uint32_t hi, uint32_t lo) const {
        const uint32_t regs[3] = {kRegHubpVmid0, kRegHubpPrimHi, kRegHubpPrimLo};
        const uint32_t vals[3] = {vmid, hi & kSurfaceHiMask, lo};
        for (uint32_t i = 0; i < 3; ++i)
            if (!mmioWrite(regs[i], vals[i])) return false;
        for (uint32_t i = 0; i < 3; ++i) {
            uint32_t v = 0;
            if (!mmioRead(regs[i], v)) return false;
            // The high address word carries status above the 16-bit address field; verify only
            // the field this write owns. VMID0 and the low word read back exactly.
            const uint32_t want = (i == 1) ? (vals[i] & kSurfaceHiMask) : vals[i];
            const uint32_t got = (i == 1) ? (v & kSurfaceHiMask) : v;
            if (got != want) return false;
        }
        return true;
    }

    // Restore the registers this transaction actually configured, under the same rules that
    // the comment above restoreSwapRegs states: never touch the address pair or the flip
    // status after HOME is confirmed. SURFACE_CONTROL / TILING_CONFIG / RETURN_CONTROL are
    // never written by this transaction; FlipCtl/FlipCtl2 are hardware status. Everything else
    // is written with only its owned fields (restoreMask) and proved with the same mask, so
    // read-only status inside the word (SCL_MODE CURRENT/RD, LB_NUM_PARTITIONS_C) can never
    // turn a confirmed HOME into a reported rollback failure.
    //
    // The write and the proof are separate so rollback() can hold the OTG master update lock
    // across the whole write set and then prove it after the update is released: these
    // DSCL/HUBP/DLG/OTG words are double-buffered, and scattering them unlocked onto a live
    // scanning pipe can tear a frame or leave a pending value that never commits.
    bool writeRestoreRegisters(uint32_t *failReg = nullptr, uint32_t *expected = nullptr) const {
        if (failReg) *failReg = 0;
        for (uint32_t i = 0; i < kTrackedCount; ++i) {
            const uint32_t reg = kTrackedRegs[i];
            if (restoreExcluded(reg)) continue;
            const uint32_t want = fSnap.value[i] & restoreMask(reg);
            if (!mmioWrite(reg, want)) {
                if (failReg) *failReg = reg;
                if (expected) *expected = want;
                return false;
            }
        }
        return true;
    }
    bool verifyRestoreRegisters(uint32_t *failReg = nullptr, uint32_t *expected = nullptr,
                                uint32_t *got = nullptr) const {
        if (failReg) *failReg = 0;
        for (uint32_t i = 0; i < kTrackedCount; ++i) {
            const uint32_t reg = kTrackedRegs[i];
            if (restoreExcluded(reg)) continue;
            const uint32_t mask = restoreMask(reg);
            const uint32_t want = fSnap.value[i] & mask;
            uint32_t v = 0;
            if (!mmioRead(reg, v) || (v & mask) != want) {
                if (failReg) *failReg = reg;
                if (expected) *expected = want;
                if (got) *got = v;
                return false;
            }
        }
        return true;
    }

    bool readAperture(Aperture &ap) const {
        return mmioRead(kRegFbBase, ap.fbBase) && mmioRead(kRegFbTop, ap.fbTop) &&
               mmioRead(kRegAgpBot, ap.agpBot) && mmioRead(kRegAgpTop, ap.agpTop);
    }

    // Start-from state: firmware surface in the native timing, no fault, nobody's VMID.
    bool preflight(const Aperture &ap, uint32_t homeVmid) const {
        uint32_t fault = 0, cntl = 0, otg = 0, odm = 0, sel = 0, surfCfg = 0, ret = 0,
                 surfCtl = 0, tiling = 0, vpStart = 0, vpDim = 0, pitch = 0, flip2 = 0,
                 homeLo = 0, homeHi = 0, earliestLo = 0, earliestHi = 0;
        if (!mmioRead(kRegVmFaultStatus, fault) || (fault & 0xffffu)) return false;
        if (!mmioRead(kRegHubpCntl, cntl) || (cntl & kHubpUnsafeCntl)) return false;
        if (!mmioRead(kRegOtgControl, otg) || (otg & kOtgEnabledMask) != kOtgEnabledMask) return false;
        if (!mmioRead(kRegOdmSelect, odm) || (odm & kOdmSinglePipeMask)) return false;
        if (!mmioRead(kRegOtgGlobalCtl2, sel) || (sel & kOtgLockSelMask)) return false;
        if (!mmioRead(kRegHubpSurfaceConfig, surfCfg) || (surfCfg & kOrientationMask) ||
            !supportedDcnFormat(surfCfg & kFormatMask))
            return false;
        if (!mmioRead(kRegHubpReturnCtl, ret) || (ret & kRedBlueMask) != kArgbRedBlue) return false;
        if (!mmioRead(kRegHubpSurfaceCtl, surfCtl) || (surfCtl & kUnsafeSurfaceCtl)) return false;
        if (!mmioRead(kRegHubpTilingConfig, tiling) || (tiling & kSwizzleMask)) return false;
        if (!mmioRead(kRegHubpViewportStart, vpStart) || (vpStart & kExtentMask)) return false;
        if (!mmioRead(kRegHubpViewportDim, vpDim) ||
            (vpDim & kExtentMask) != ((fPanel.rasterH << 16) | fPanel.rasterW))
            return false;
        if (!mmioRead(kRegHubpPitch, pitch) || (pitch & kStrideMask) != (fPanel.rowBytes / 4u - 1u))
            return false;
        if (!mmioRead(kRegHubpFlipCtl2, flip2) || (flip2 & kFlip2UnsafeMask)) return false;
        uint32_t vmidReg = 0;
        if (!mmioRead(kRegHubpVmid0, vmidReg) || (vmidReg & 0xfu) != homeVmid) return false;
        // The firmware surface the pipe scans now must be inside the FB aperture, with both
        // address registers agreeing.
        if (!mmioRead(kRegHubpPrimLo, homeLo) || !mmioRead(kRegHubpPrimHi, homeHi) ||
            !mmioRead(kRegHubpEarliestLo, earliestLo) || !mmioRead(kRegHubpEarliestHi, earliestHi))
            return false;
        if (homeLo != earliestLo || (homeHi & kSurfaceHiMask) != (earliestHi & kSurfaceHiMask))
            return false;
        const uint64_t home = (static_cast<uint64_t>(homeHi & 0xffffu) << 32) | homeLo;
        const uint64_t surfBytes = static_cast<uint64_t>(fPanel.rowBytes) * fPanel.rasterH;
        if (!home || (home % kPageBytes) || ap.fbBase > ap.fbTop ||
            (home >> 24) < ap.fbBase || ((home + surfBytes - 1ull) >> 24) > ap.fbTop)
            return false;
        return true;
    }

    bool fillPageTable(const Backing &b, const TableSlot &dst, uint32_t pageCount) const {
        if (!dst.table || !b.physPage || pageCount > kMaxPages) return false;
        // Validate the reserved (cursor BO) range and every entry before touching the table:
        // an invalid mapping must leave the whole transaction refused, never half-written.
        if (b.reservedPageCount) {
            if (!b.reservedPtes ||
                !phx::dcncur::cursorPteRangeValid(pageCount, b.reservedPageStart, b.reservedPageCount))
                return false;
            for (uint32_t i = 0; i < b.reservedPageCount; ++i) {
                const uint64_t page = b.reservedPtes[i] & kPhysPageMask;
                if (b.reservedPtes[i] != (page | kPteLeafFlags) || !validPhysPage(page)) return false;
            }
        }
        for (uint32_t page = 0; page < kMaxPages; ++page) dst.table[page] = 0;
        for (uint32_t page = 0; page < pageCount; ++page) {
            uint64_t phys = 0;
            if (!b.physPage(b.physCtx, page, phys)) return false;
            uint64_t pte = 0;
            if (!encodeLeaf(phys, pte)) return false;
            dst.table[page] = pte;
        }
        // The cursor BO the plane fill just zeroed. It is mapped at a fixed top-of-table offset
        // in every slot, so the same VA offset stays valid as swap() rotates frames.
        for (uint32_t i = 0; i < b.reservedPageCount; ++i)
            dst.table[b.reservedPageStart + i] = b.reservedPtes[i];
#if defined(__x86_64__) && defined(KERNEL)
        // DCN/MMHUB walks this root through its own cache. Write back every 64-byte line of the
        // 64 KiB table and fence before the context can point at it, so a stale cached line can
        // never be consumed (the same sequence zcFlushTable uses in phxfb.cpp).
        for (uint64_t offset = 0; offset < kPageTableBytes; offset += 64)
            __asm__ __volatile__("clflush (%0)" ::
                                 "r"(reinterpret_cast<uint8_t *>(dst.table) + offset) : "memory");
        __asm__ __volatile__("mfence" ::: "memory");
#endif
        return true;
    }

    // Per-slot ownership: a slot is ours only after programContext() committed its root word
    // (step 5). Anything else at that vmid belongs to someone else (firmware, another driver
    // instance) and is never cleared. fOwnedContext holds the exact words we wrote, so a
    // foreign context -- or one the hardware has since changed -- is detected, not reclaimed.
    bool ownsContext(uint32_t vmid) const {
        return vmid >= kFirstVmid && vmid < kFirstVmid + kSlotCount && fOwned[vmid - kFirstVmid];
    }
    void disown(uint32_t vmid) {
        if (vmid >= kFirstVmid && vmid < kFirstVmid + kSlotCount) fOwned[vmid - kFirstVmid] = false;
    }

    // Drop a slot's VM context if, and only if, the given vmid is not the one scanning, the
    // slot was programmed by this session, and its words still read as exactly what we wrote
    // (or are already zero). An unowned vmid is never touched; it must already read clear for
    // this to report success. Used by swap() to retire the previous frame's slot; the live one
    // is refused.
    bool clearContextIfOwned(uint32_t vmid) {
        if (vmid == fSnap.vmid) return false;
        if (!ownsContext(vmid)) {
            // Not ours: confirm it is empty but never clear a foreign context.
            for (uint32_t field = 0; field < kContextFields; ++field) {
                uint32_t v = 0;
                if (!mmioRead(vmCtxReg(vmid) + field, v) || v != 0) return false;
            }
            return true;
        }
        const uint32_t slot = vmid - kFirstVmid;
        bool any = false;
        for (uint32_t field = 0; field < kContextFields; ++field) {
            uint32_t v = 0;
            if (!mmioRead(vmCtxReg(vmid) + field, v)) return false;
            if (v == 0) continue;
            if (v != fOwnedContext[slot][field]) return false;   // not the words we programmed
            any = true;
        }
        if (!any) { disown(vmid); return true; }   // already clear
        return clearContext(vmid);
    }

    // Drop the VM context rollback() is retiring, but only when this session actually
    // programmed this vmid and the words are still the ones it wrote. Ownership is the
    // contract: an unowned vmid is a no-op success (nothing to release) and is never read or
    // cleared, so an early failure before programContext() cannot erase a foreign context.
    // The out-params name the exact word that refused when an owned context cannot be retired.
    bool releaseContextIfOwned(uint32_t vmid, uint32_t *failReg = nullptr,
                               uint32_t *expected = nullptr, uint32_t *got = nullptr) {
        if (failReg) *failReg = 0;
        if (vmid < kFirstVmid || vmid >= kFirstVmid + kSlotCount) return false;
        const uint32_t slot = vmid - kFirstVmid;
        if (!fOwned[slot]) return true;   // this session never programmed this vmid
        uint32_t current[kContextFields] = {};
        for (uint32_t field = 0; field < kContextFields; ++field) {
            if (!mmioRead(vmCtxReg(vmid) + field, current[field])) {
                if (failReg) *failReg = vmCtxReg(vmid) + field;
                return false;
            }
        }
        bool any = false;
        for (uint32_t field = 0; field < kContextFields; ++field) {
            if (current[field] == 0) continue;                       // already clear
            if (current[field] != fOwnedContext[slot][field]) {      // changed under us
                if (failReg) *failReg = vmCtxReg(vmid) + field;
                if (expected) *expected = fOwnedContext[slot][field];
                if (got) *got = current[field];
                return false;
            }
            any = true;
        }
        if (!any) { disown(vmid); return true; }
        return clearContext(vmid, failReg, expected, got);
    }

    Result execute(const ModeEntry &mode, const Backing &b) {
        Result r;
        r.stage = kStagePreflight;
        if (!geometryValid(fPanel) || !b.present || !b.width || !b.height || !b.pitchBytes)
            return fail(r, kTxBadArgs);
        if (b.width != mode.backingW || b.height != mode.backingH || b.pitchBytes != mode.pitch)
            return fail(r, kTxBadArgs);
        // Exactly one scaled plan exists; a different backing has no plan to apply.
        if (b.width != kScaledBackingW || b.height != kScaledBackingH) return fail(r, kTxBadArgs);
        DlgWords words;
        if (!dlgWords(panelPlan(kPlanScaled, fPanel.refKhz), words)) return fail(r, kTxBadArgs);
        if (words.hTotal != fPanel.hTotal) return fail(r, kTxBadArgs);
        if (words.refFreqToPix != refFreqToPixFreq(fPanel.refKhz, fPanel.pixelClockHz / 1000u))
            return fail(r, kTxBadArgs);
        if (words.dstDimensions == 0) return fail(r, kTxBadArgs);
        uint32_t planDpp = 0;
        if (!panelDmlGet(panelPlan(kPlanScaled, fPanel.refKhz), "clk.dppclk_khz", &planDpp))
            return fail(r, kTxBadArgs);

        ScaleRequest sr;
        sr.srcW = b.width; sr.srcH = b.height;
        sr.dstW = fPanel.rasterW; sr.dstH = fPanel.rasterH;
        ScalePlan sp;
        ScalerRefusal why = kScalerOk;
        if (!planScale(sr, sp, why) || !planUses4Tap116(sp)) return fail(r, kTxBadArgs);
        const uint32_t pitchPixels = b.pitchBytes / 4u;
        if (pitchPixels < b.width || pitchPixels - 1u > kStrideMask || (b.pitchBytes & 3u))
            return fail(r, kTxBadArgs);
        const uint64_t footprint = static_cast<uint64_t>(b.pitchBytes) * b.height;
        const uint64_t bytes = (footprint + kPageBytes - 1ull) & ~(kPageBytes - 1ull);
        const uint32_t pages = static_cast<uint32_t>(bytes / kPageBytes);
        if (!pages || pages > kMaxPages) return fail(r, kTxVram);
        if (!b.tables || !b.tables->ready() || !b.physPage) return fail(r, kTxBadArgs);
        for (uint32_t i = 0; i < kSlotCount; ++i)
            if (b.tables->slot[i].phys > kAddressLimit - kPageTableBytes) return fail(r, kTxBadArgs);
        uint32_t dcnFormat = 0;
        if (!dcnPixelFormatFor(b.pixelFormat, dcnFormat)) return fail(r, kTxBadArgs);

        // DPPCLK gate: a DSCL write outside its clock domain is not retained.
        if (!fDpp.verified || fDpp.measuredKhz < planDpp) {
            r.stage = kStageDpp;
            return fail(r, kTxDppClock);
        }

        Aperture ap;
        if (!readAperture(ap)) return fail(r, kTxPreflight);
        uint32_t vmidReg = 0;
        if (!mmioRead(kRegHubpVmid0, vmidReg)) return fail(r, kTxPreflight);
        const uint32_t homeVmid = vmidReg & 0xfu;
        if (!preflight(ap, homeVmid) || !idle()) return fail(r, kTxPreflight);
        if (!slotVaClearOfApertures(slotVa(0), static_cast<uint64_t>(kMaxPages) * kPageBytes, ap))
            return fail(r, kTxVram);

        r.stage = kStageSnapshot;
        if (!takeSnapshot(kFirstVmid)) return fail(r, kTxMmio);
        systemApertureWords(ap, fSnap.apertureLow, fSnap.apertureHigh);
        uint32_t l1 = 0;
        if (!mmioRead(kRegHubpL1TlbCntl, l1)) return fail(r, kTxMmio);
        fSnap.l1Tlb = l1;
        // Slot 0 is the only candidate during applyMode; its root is not the scanning one.
        if (!fillPageTable(b, b.tables->slot[0], pages)) return fail(r, kTxBadArgs);
        // From here on a rollback is possible.
        fSnap.valid = true;
        fWrote = false;
        r.started = true;

        r.stage = kStageLock;
        if (!lock(true)) {
            // Preserve why the master update lock was refused: the raw OTG state and the HUBP
            // flip control word (pending/update-locked) that lock() saw.
            uint32_t st = 0, fl = 0;
            if (mmioRead(kRegOtgMasterLock, st) && mmioRead(kRegHubpFlipCtl, fl))
                r.failDetail = (st & 0xffffu) | ((fl & 0xffffu) << 16);
            return recover(r, kTxLockTimeout);
        }
        fWrote = true;   // from here every failure path must restore

        // Each stage below is checked as soon as it completes, so a mismatch cannot carry the
        // transaction on to a later stage and report the wrong place. failDetail names the
        // exact sub-step inside the stage.
        r.stage = kStageScaler;
        if (!programScaler(sp, fMmio, why)) {
            r.failDetail = static_cast<uint32_t>(why);
            (void)lock(false);
            return recover(r, kTxMmio);
        }
        r.stage = kStageHubp;
        uint32_t sub = 1;
        bool ok = mmioWrite(kRegHubpViewportStart, 0u);
        if (ok) { ++sub; ok = mmioWrite(kRegHubpViewportDim,
                                        ((sp.viewportH & 0x3fff) << 16) | (sp.viewportW & 0x3fff)); }
        if (ok) { ++sub; ok = mmioWrite(kRegHubpPitch, (pitchPixels - 1u) & kStrideMask); }
        if (ok) { ++sub; ok = rmw(kRegHubpSurfaceConfig, kFormatMask | kOrientationMask, dcnFormat); }
        if (ok) { ++sub; ok = rmw(kRegCnvcPixelFormat, kFormatMask, dcnFormat); }
        if (!ok) {
            r.failDetail = sub;
            (void)lock(false);
            return recover(r, kTxMmio);
        }
        r.stage = kStageDlg;
        sub = 1;
        ok = mmioWrite(kRegBlankOffset0, words.blankOffset0);
        if (ok) { ++sub; ok = mmioWrite(kRegDstDimensions, words.dstDimensions); }
        if (ok) { ++sub; ok = mmioWrite(kRegDstAfterScaler, words.dstAfterScaler); }
        if (ok) { ++sub; ok = mmioWrite(kRegRefFreqToPixFreq, words.refFreqToPix); }
        if (!ok) {
            r.failDetail = sub;
            (void)lock(false);
            return recover(r, kTxMmio);
        }
        r.stage = kStageOtg;
        sub = 1;
        ok = mmioWrite(kRegOtgVstartup, words.otgVstartup);
        if (ok) { ++sub; ok = mmioWrite(kRegOtgVupdate, words.otgVupdate); }
        if (ok) { ++sub; ok = mmioWrite(kRegOtgVready, words.otgVready); }
        if (!ok) {
            r.failDetail = sub;
            (void)lock(false);
            return recover(r, kTxMmio);
        }
        r.stage = kStageContext;
        // Aperture/L1TLB prelude writes are 0x101..0x103; programContext() reports its own
        // 1..7 sub-step through ctxStep.
        uint32_t ctxStep = 0;
        bool ctxOk = mmioWrite(kRegHubpSysAperLow, fSnap.apertureLow);
        if (!ctxOk) {
            r.failDetail = 0x101u;
        } else if (!(ctxOk = mmioWrite(kRegHubpSysAperHigh, fSnap.apertureHigh))) {
            r.failDetail = 0x102u;
        } else if (!(ctxOk = mmioWrite(kRegHubpL1TlbCntl, kL1TlbEnableSysMode3))) {
            r.failDetail = 0x103u;
        } else if (!(ctxOk = programContext(kFirstVmid, slotVa(0),
                                            phx::dcncur::cursorContextPages(b.reservedPageCount != 0, pages),
                                            b.tables->slot[0].phys, &ctxStep))) {
            r.failDetail = ctxStep;
        }
        if (!ctxOk) {
            (void)lock(false);
            return recover(r, kTxMmio);
        }
        r.stage = kStageAddress;
        // The lock is held here, so the update-locked bit is expected; only the peer pipes
        // must be idle before the address changes.
        if (!peersIdle()) {
            r.failDetail = 1;
            (void)lock(false);
            return recover(r, kTxMmio);
        }
        // The cursor BO is translated through HUBP's VMID: disable it before the VMID/address
        // change and re-point it at slot 0 inside the same OTG-locked window.
        if (fCursorProgram) (void)fCursorProgram(fCursorCtx, -1);
        ok = mmioWrite(kRegHubpVmid0, (vmidReg & ~0xfu) | kFirstVmid) &&
             mmioWrite(kRegHubpPrimHi, static_cast<uint32_t>(slotVa(0) >> 32) & kSurfaceHiMask) &&
             mmioWrite(kRegHubpPrimLo, static_cast<uint32_t>(slotVa(0)));
        if (ok && fCursorProgram) (void)fCursorProgram(fCursorCtx, 0);
        ok = ok && lock(false);
        if (!ok) {
            r.failDetail = 2;
            (void)lock(false);
            return recover(r, kTxMmio);
        }
        r.stage = kStageLatch;
        if (!waitLatched(kFirstVmid, slotVa(0))) {
            r.failDetail = latchDetail(slotVa(0));
            return recover(r, kTxLatency);
        }
        r.surfaceLatched = true;
        r.status = kTxOk;
        return r;
    }

    // A failure after the snapshot: undo it and keep the original failure code, unless the
    // undo itself could not confirm (then the code says so).
    Result recover(Result r, Tx why) {
        (void)lock(false);
        // Preserve where the transaction failed before the rollback overwrites `stage` with
        // kStageHome: callers need the failing step even when the undo itself succeeds.
        if (r.failedStage == kStageNone) r.failedStage = r.stage;
        r.stage = kStageHome;
        const Result home = rollback();
        r.homeConfirmed = home.homeConfirmed;
        r.registersRestored = home.registersRestored;
        r.contextReleased = home.contextReleased;
        r.failReg = home.failReg;
        r.failExpected = home.failExpected;
        r.failGot = home.failGot;
        r.rolledBack = home.status == kTxOk;
        if (home.status == kTxHomeFailed) r.status = kTxHomeFailed;
        else if (home.status != kTxOk) {
            // A failed undo is the more urgent signal: surface its exact sub-step in place of
            // the original (already preserved in failedStage).
            r.status = kTxRollbackFailed;
            r.failDetail = home.failDetail;
        } else r.status = why;
        return r;
    }

    Result rollback() {
        Result r;
        if (!fSnap.valid) { r.status = kTxOk; r.homeConfirmed = true; return r; }
        r.started = true;
        // Nothing reached the pipe (the lock was never granted): the registers are already
        // the snapshot, so this is a confirmed no-op rather than a failed restore.
        if (!fWrote) {
            r.homeConfirmed = true;
            r.contextReleased = true;
            r.registersRestored = true;
            fSnap.valid = false;
            r.status = kTxOk;
            return r;
        }
        const uint32_t homeLo = fSnap.value[indexOf(kRegHubpPrimLo)];
        // Never write the high word's [31:16] status back as address: only [15:0] is the
        // SURFACE_ADDRESS_HIGH field (see kSurfaceHiMask).
        const uint32_t homeHi = fSnap.value[indexOf(kRegHubpPrimHi)] & kSurfaceHiMask;
        const uint32_t homeVmid = fSnap.value[indexOf(kRegHubpVmid0)] & 0xfu;
        r.stage = kStageHome;
        if (!lock(true)) { r.status = kTxHomeFailed; return r; }
        // The pipe is about to leave this session's slots: the cursor BO is not mapped in the
        // firmware VMID, so its enable bits must be cleared before the address changes. Done
        // under the same OTG lock that performs the HOME.
        if (fCursorProgram) (void)fCursorProgram(fCursorCtx, -1);
        const bool wrote = mmioWrite(kRegHubpVmid0, (fSnap.value[indexOf(kRegHubpVmid0)] & ~0xfu) | homeVmid) &&
                           mmioWrite(kRegHubpPrimHi, homeHi) &&
                           mmioWrite(kRegHubpPrimLo, homeLo);
        const bool released = lock(false);
        if (!wrote || !released ||
            !waitLatched(homeVmid, (static_cast<uint64_t>(homeHi) << 32) | homeLo)) {
            r.status = kTxHomeFailed;
            return r;
        }
        r.homeConfirmed = true;
        // Only after home is confirmed may the context and the register set go back. The
        // address pair and the flip status are deliberately NOT rewritten here: waitLatched()
        // just proved them, and rewriting them re-arms the pipe and voids that proof.
        r.stage = kStageRestore;
        // Retire the last active slot's VM context first. The pipe scans home now, so the
        // context is idle; the out-params name the exact word if it refuses. A failure here
        // does not stop the register restore: leaving the scaler programmed on a home surface
        // is worse than reporting both results.
        uint32_t ctxReg = 0, ctxExpected = 0, ctxGot = 0;
        r.contextReleased = releaseContextIfOwned(fSnap.vmid, &ctxReg, &ctxExpected, &ctxGot);
        // DSCL/HUBP/DLG/OTG words are double-buffered. Restore the whole set while the OTG
        // master update lock is held so it commits in one update (no tearing on the live
        // raster and no pending word left behind), then prove the owned fields after release.
        const bool locked = lock(true);
        uint32_t failReg = 0, expected = 0, got = 0;
        const bool restoreWrote = writeRestoreRegisters(&failReg, &expected);
        const bool unlocked = locked ? lock(false) : false;
        const bool verified = restoreWrote && unlocked && verifyRestoreRegisters(&failReg, &expected, &got);
        r.registersRestored = verified;
        if (!r.registersRestored) {
            r.failReg = failReg;
            r.failExpected = expected;
            r.failGot = got;
            if (!locked) {
                r.failDetail = kRollbackFailMarker | kRollbackSubLock;
            } else {
                uint32_t idx = 0;
                for (uint32_t i = 0; i < kTrackedCount; ++i)
                    if (kTrackedRegs[i] == failReg) { idx = i; break; }
                r.failDetail = kRollbackFailMarker | kRollbackSubRegisters | ((idx & 0xffu) << 8);
                if (!restoreWrote) r.failDetail |= kRollbackRegWriteFailed;
            }
            r.status = kTxRollbackFailed;
            return r;
        }
        if (!r.contextReleased) {
            r.failReg = ctxReg;
            r.failExpected = ctxExpected;
            r.failGot = ctxGot;
            r.failDetail = kRollbackFailMarker | kRollbackSubContext;
            r.status = kTxRollbackFailed;
            return r;
        }
        fSnap.valid = false;
        fWrote = false;
        r.status = kTxOk;
        return r;
    }

    static uint32_t indexOf(uint32_t reg) {
        for (uint32_t i = 0; i < kTrackedCount; ++i)
            if (kTrackedRegs[i] == reg) return i;
        return 0;
    }
    static Result fail(Result r, Tx why) { r.status = why; return r; }

    MmioOps fMmio{};
    Timing fTiming{};
    PanelGeometry fPanel{};
    DppClock fDpp{};
    bool fWired = false;
    bool fScalerVerified = false;
    bool fWrote = false;   // a register write was issued since the snapshot
    // VM-context ownership: only a slot whose root this session committed may be cleared.
    bool fOwned[kSlotCount] = {};
    uint32_t fOwnedContext[kSlotCount][kContextFields] = {};
    Snapshot fSnap{};
    CursorProgramFn fCursorProgram = nullptr;
    void *fCursorCtx = nullptr;
};

}  // namespace scanout
}  // namespace hidpi
}  // namespace phx
