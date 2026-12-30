// PhxFB: the 780M's display as an IOFramebuffer that PhxAccel (NMXAccel) composites for WindowServer.
// Like NullMoth's NMIntelFB (phase 1), it takes over the mode the firmware (GOP) already lit, at boot in place of the
// firmware framebuffer (IONDRV), and writes nothing to the display engine: the scan-out surface is the boot console's
// (IOPlatformExpert::getConsoleInfo), the accelerator's display pipe copies each finished frame into a write-combined CPU
// mapping of it, and a timer at the panel's refresh (measured on the display engine, measureRefresh) stands in for the VBL
// interrupt WindowServer paces an accelerated display on.
#include <IOKit/IOLib.h>
#include <IOKit/pci/IOPCIDevice.h>
#include <IOKit/graphics/IOFramebuffer.h>
#include <IOKit/graphics/IODisplay.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <pexpert/pexpert.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IORangeAllocator.h>
#include <IOKit/IOSubMemoryDescriptor.h>
#include <libkern/c++/OSObject.h>
#include <libkern/OSAtomic.h>
#include <libkern/locks.h>
#include <libkern/c++/OSData.h>
#include <sys/sysctl.h>
#include <kern/thread_call.h>
#include <kern/clock.h>
#include <sys/errno.h>
#include "nvrm_vram_abi.h"
#include "nvrm_gpuva_abi.h"
#include "../PhxHardwarePolicy.hpp"
#include "phx_panel_timing.h"
#include "phx_otg_vbl_pll.h"
#include "phx_dcn_zerocopy.h"
#include "phxfb_10bit.h"
#include "../../amd/phx_dcn314_deepcolor.h"
#include "phx_dcn_handoff.h"   // the #30 -> #29 versioned handoff: layout admission, page table, release points
#include "phx_dcn_cursor.h"
#include "phx_backlight_power.h"   // Item #38: user brightness vs transient dim/sleep state machine
#include "phx_dcn_home.h"   // read-only HOME evidence: epoch, outcome, VMID, address-match
#include "phx_zc_obs.h"     // bounded, opt-in old-front replace/release observation (opaque ids only)
#include "phx_panel_size.h"
#include "phx_drr_refresh.h"
#include "phx_hidpi_modes.h"
#include "phx_hidpi_scanout.h"
#include "phx_hidpi_present.h"
#include "phx_zc_policy.h"
#include "phx_m2_boot_policy.h"
#include "phx_m2_arm_policy.h"

static volatile int gPhxM2BootMode = 0;
static phx::m2::ArmPolicy gPhxM2ArmPolicy;
static volatile bool gPhxM2ManualOverride = false;
static volatile bool gPhxM2ArmCompleted = false;
static volatile bool gPhxM2ArmSucceeded = false;
static volatile bool gPhxM2Fault = false;

extern "C" bool phxAccelNmxRegistered();
extern "C" bool phxAccelApplyM2Sequence();
extern "C" bool phxAgdcAutoArm();
extern "C" bool phxHoldIsActive();
extern "C" bool phxHoldAutoRelease();
extern "C" void phxAccelSetIopTuning(int sse, int vsync);
extern "C" void phxM2NoteManualOverride() { gPhxM2ManualOverride = true; }
static void phxfb_m2_poll(thread_call_param_t, thread_call_param_t);
static void phxfb_start_m2_poll();
static void phxfb_stop_m2_poll();

void phxAgdcInstall();   // phxagdc.cpp: the AppleGraphicsDeviceControl that reports this panel (debug.phxagdc)
void phxAgdcRemove();
void phxHoldInit(IOService *fb, unsigned bootHoldSec);   // phxagdc.cpp: debug.phxfb_hold keeps this framebuffer (and so the GPU) busy

#define PFBLOG(fmt, ...) IOLog("PhxFB: " fmt "\n", ##__VA_ARGS__)

// Layer 3 quiesce barrier, implemented in nvrm-accel.cpp (same kext, separate translation unit).
// They are no-ops until the asynchronous engine has been initialised by the first gated flip.
extern "C" int  phxAccelIopAsyncDrainAll(void);
extern "C" int  phxAccelIopAsyncActive(void);
extern "C" int  phxAccelIopAsyncReady(void);
extern "C" int  phxAccelIopAsyncEnsureReady(void);
extern "C" void phxAccelIopAsyncHoldAll(void);
extern "C" void phxAccelIopAsyncResumeAll(void);
extern "C" void phxAccelIopAsyncClearFaultLatch(void);

static int gAlias = 1;
SYSCTL_INT(_debug, OID_AUTO, phxfb_alias, CTLFLAG_RW | CTLFLAG_LOCKED, &gAlias, 0,
           "1 = frames are copied into the scan-out through its system-RAM address (the carve-out), 0 = through the GPU's BAR");
int gPhxZeroCopy = 0;
static thread_call_t gPhxM2PollCall = nullptr;
static volatile bool gPhxM2PollStopping = false;
static volatile uint32_t gPhxM2PollBusy = 0;
// Item #47: opt-in 30-bit SDR (ARGB2101010). DEFAULT OFF. With this 0 the framebuffer
// advertises exactly the origin/main depth table and every present path keeps narrowing l10r,
// so the proven 8-bit stack is unchanged. Turn it on with -phxfb10bit / phxfb10bit=1 or
// debug.phxfb_10bit=1; it is additionally gated on the live DP stream already being 10bpc RGB.
int gPhx10Bit = 0;
// Where the current gate value came from (off / nvram / boot-arg / sysctl), published as
// PhxFB10BitGateSource. Kept apart from gPhx10Bit so a reader can still tell boot precedence
// from a runtime toggle.
static int gPhx10BitSource = (int)phx::fb10::kGateOff;
// Count of depth-table refresh notifications actually delivered to WindowServer/CoreDisplay.
static uint32_t gPhx10BitNotifyCount = 0;
// Item #81: count of delivered panel-size and multi-refresh mode-table notifications.
static uint32_t gPhxPanelSizeNotifyCount = 0;
static uint32_t gPhxDrrNotifyCount = 0;
// Item #81: opt-in multi-refresh table and OTG0 DRR vertical-total switching. DEFAULT OFF:
// with this 0 the legacy mode table and every timing register path are byte-identical.
int gPhxDrr = 0;
static int phxfb_10bit_sysctl SYSCTL_HANDLER_ARGS;
static int phxfb_drr_sysctl SYSCTL_HANDLER_ARGS;
static int phxfb_reprobe_sysctl SYSCTL_HANDLER_ARGS;
SYSCTL_PROC(_debug, OID_AUTO, phxfb_drr, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, nullptr, 0,
            phxfb_drr_sysctl, "I",
            "1 = offer 60 Hz twins of the mode table backed by OTG0 DRR vertical-total switching; 0 = legacy single-refresh table (default)");
SYSCTL_PROC(_debug, OID_AUTO, phxfb_reprobe, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, nullptr, 0,
            phxfb_reprobe_sysctl, "I",
            "read: active panel refresh in mHz; write 1: re-measure live OTG0 refresh/timing (e.g. after boot eDP 120Hz switch) and rebuild mode table");
SYSCTL_PROC(_debug, OID_AUTO, phxfb_10bit, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, nullptr, 0,
            phxfb_10bit_sysctl, "I",
            "1 = advertise the opt-in 30-bit (ARGB2101010) SDR depth when the live eDP stream is 10bpc; 0 = 8-bit only (default)");
static int phxfb_10bit_notifies_sysctl SYSCTL_HANDLER_ARGS;
SYSCTL_PROC(_debug, OID_AUTO, phxfb_10bit_notifies, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 0,
            phxfb_10bit_notifies_sysctl, "I",
            "count of 10-bit depth-table refresh notifications delivered (read-only)");
// Layer 3: the asynchronous zero-copy flip gate. DEFAULT OFF. The asynchronous path is used only
// when this AND debug.nvaccel_iop_async AND debug.nvaccel_iop_flip AND debug.phxfb_zerocopy are 1;
// with this 0 the framebuffer behaves exactly like the proven synchronous 658A4E03 build.
int gPhxZcAsync = 0;
static int phxfb_zc_async_sysctl SYSCTL_HANDLER_ARGS;
SYSCTL_PROC(_debug, OID_AUTO, phxfb_zc_async, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
            nullptr, 0, phxfb_zc_async_sysctl, "I",
            "1 = run PhxAMDFB zero-copy flips on the asynchronous thread_call worker (also needs "
            "debug.nvaccel_iop_async, debug.nvaccel_iop_flip and debug.phxfb_zerocopy); 0 = proven synchronous path (default)");
static SInt64 gZcFlips, gZcFaults, gZcFallbacks, gZcReuses, gZcTlbFlushes, gZcPendingWaits;
static SInt64 gZcNotReadyAperture, gZcNotReadyGeometry, gZcNotReadyPeer;
static SInt64 gZcScaledWakeDeferred;
static SInt64 gZcNotReadyFlipRead, gZcNotReadyPending, gZcNotReadyScaledHome;
static SInt64 gZcHomePendingConfirmed, gZcHomePendingUnconfirmed;
// F3 read-only probe: the geometry of the most recent zcFlip surface and how many flips arrived with a
// surface size other than the panel raster. The latter is the direct evidence that WindowServer is
// handing the pipe the HiDPI backing (2880x1800) rather than the downscaled endpoint (2560x1600).
static SInt64 gZcLastW, gZcLastH, gZcLastPitch, gZcScaledAttempts;
// The Presented handoff (build 36 v2): a frame is counted here only after its OWN HUBP latch was confirmed and
// the PhxBringup fence accepted the exact (object, version, backing, head, latch token). The unconfirmed counter
// is the fail-closed side: a programmed flip displaced before it latched, or a latch the service refused.
static SInt64 gZcPresented, gZcPresentUnconfirmed, gZcPresentRefused, gZcPresentUnresolved;
// The canonical-backing lease (gap 3): frames scanned through PhxBringup's registry pages carry a pin; a page that
// differs from the display's own descriptor, or a pin that could not be taken, is counted and the flip loses its
// Presented evidence (never silently mapped from the wrong pages).
static SInt64 gZcLeaseAcquired, gZcLeaseRefused, gZcPageMismatch, gZcLeaseReleased;
// Bounded, opt-in observation record for the old-front replacement/release decision. Disabled by default; it
// holds opaque observation ids only -- never a lease, cookie or address. The ids are read-only correlation
// tokens: no kernel API accepts them and they grant no permission. See phx_zc_obs.h for the safety rule.
static phx::zcobs::Recorder gZcObs;
static SInt64 gZcObsSessionPub, gZcObsTotalPub, gZcObsDroppedPub;
static int gZcObsEnabledPub;
static int phxfb_zc_obs_sysctl SYSCTL_HANDLER_ARGS;
static int phxfb_zc_obs_dump_sysctl SYSCTL_HANDLER_ARGS;
static phx::zcobs::Dump gZcObsDumpOut;
static volatile uint32_t gZcObsDumpBusy;
static void zcObsPublish() {
    gZcObsSessionPub = (SInt64)gZcObs.session();
    gZcObsTotalPub = (SInt64)gZcObs.total();
    gZcObsDroppedPub = (SInt64)gZcObs.dropped();
    gZcObsEnabledPub = gZcObs.enabled() ? 1 : 0;
}
// The scaled HiDPI desktop (1440x900 logical, 2880x1800 backing, pitch 11520) is NOT scanned by this file: it is
// handed to the #29 scaled transaction with the verified pages and a retained pin, or the display takes its
// existing accurate fallback. It is never CPU-scaled and never silently accepted as a native geometry.
static SInt64 gZcScaledHanded, gZcScaledRefused;
// The scaled transaction (#29) installs phx::dcnzc::scaledHandoff; this file only decides whether it may be called.
inline phx::dcnzc::ScaledHandoffFn zcScaledHandoffFn() { return phx::dcnzc::scaledHandoff; }
// NullMoth P0: why a frame was not programmed. These are SEPARATE from the fallback counter on purpose -- a dark
// panel, an unsupported format, a bad geometry and a latch that never came are different faults, and folding them
// together is what hides a broken scaler behind a sleeping display.
static SInt64 gZcDropNoHead, gZcDropAsleep, gZcDropFormat, gZcDropGeometry, gZcDropLatchTimeout;
// A scaled release #29 asked for while the frame path held the lock (it was called from inside handoff()), or a
// handoff that may have written a flip without confirming its latch. The lease stays held; a later confirmed HOME
// releases it. Counted so a deferred release is visible.
static SInt64 gZcScaledReleaseDeferred;
// A handoff that reported NotTouched: the transaction provably never wrote a register, so the new pin is returned
// now and no lease is retained. Distinct from the deferred counter so an operator can tell a clean refusal from an
// unproven one.
static SInt64 gZcScaledReleaseUntouched;
// #29 scaled handoff diagnostics. gZcLeaseLastErr says why zcAcquireBackingLocked refused
// (0 ok, e.status, 100 call failed, 101 no lease, 102 no backingRef, 103 page-count mismatch,
// 104 backingRef mismatch, 105 precondition). The page pair is the span this framebuffer asked
// for vs the page count the registry answered; the scaled pair mirrors fHiDpi.last() after each
// handoff. Read-only and opaque: no identity, lease or address is exposed.
static int gZcLeaseLastErr = 0;
static SInt64 gZcLeaseReqPages = 0, gZcLeaseAcqPages = 0;
static SInt64 gZcScaledNoPresent = 0;
// Scaled frames handed with NO pending composited version: the compositor re-presented the frame already on the
// pipe (or the surface had no newer Composited version). The registry pin and every page are still verified; the
// frame is scanned without Presented evidence, exactly as the native path scans the same kind of transaction.
static SInt64 gZcScaledScanOnly = 0;
static int gZcScaledLastAdm = 0, gZcScaledLastTx = 0;
// First-failure snapshot for the scaled handoff. gZcScaledLastAdm/LastTx are refreshed on every
// call, so the very next frame (often kAdmissionNoFrame while the producer catches up) would
// overwrite the one transaction that actually refused. These four are written only for a real
// transaction failure and preserve it until the next one; they never expose addresses.
static int gZcScaledFailAdm = 0, gZcScaledFailTx = 0, gZcScaledFailStage = 0;
static unsigned int gZcScaledFailDetail = 0;
static int gZcScaledFailLogged = 0;
// The scaled leases this framebuffer handed to #29, with the head each was pinned for. #29 never names a head;
// this ring is how a release (HOME, or a newer frame's own confirmed latch) reaches the right one.
static void zcScaledReleaseThunk(uint64_t lease);
static int gZcLastStatus = 0;
static unsigned int gZcLastFmt = 0;
// The authoritative explicit-disable result, detached from the framebuffer instance so a sysctl
// read can never race stop()/fZcLock teardown.  Writers hold fZcLock; a seqlock around the 80-byte
// payload makes one opaque read coherent.  The scalars are convenience mirrors only: they are
// written field by field after the payload, so a scalar epoch read before/after is NOT a
// substitute for decoding one opaque snapshot.
static phx::dcnzc::HomeRequestSnapshot gZcHomeRequestPub;
static volatile uint64_t gZcHomePubSeq = 0;
static void zcPublishHomeRequest(const phx::dcnzc::HomeRequestSnapshot &s);
static void zcReadHomeRequest(phx::dcnzc::HomeRequestSnapshot *out);
static SInt64 gZcHomeRequestPubId = 0;
static int gZcHomeStatePub = 0;
static int gZcHomeSourcePub = 0;
static SInt64 gZcHomeEpochPub = 0;
static int gZcHomeOutcomePub = 0;
static unsigned int gZcHomeVmidPub = 0xffffffffu;
static int gZcHomeAddrMatchPub = 0;
static int gZcHomeObservedPub = 0;
static int gZcHomeTerminalPub = 0;
static int gZcHomeFlagsPub = 0;
int gPhxHwCursor = 0;
static SInt64 gCurImages, gCurMoves, gCurErrors;
class PhxAMDFB;
static PhxAMDFB *gPhxFbInstance = nullptr;
// #29's scaled entry is called from zcHandOffScaledLocked WITH fZcLock already held. There is
// no extra entry lock: fZcLock is the one shared admission/teardown domain owned by this
// object. The trampoline forwards to the member adapter without taking any lock.
static PhxAMDFB *gHiDpiFb = nullptr;
static bool phxHiDpiHandoff(const phx::dcnzc::VerifiedBacking *backing, const uint64_t *pageTable,
                            uint32_t pageCount, uint32_t rasterW, uint32_t rasterH, bool planVerified);
static int phxfb_zerocopy_sysctl SYSCTL_HANDLER_ARGS;
static int phxfb_hwcursor_sysctl SYSCTL_HANDLER_ARGS;
void phxfb_refresh_bringup_policy();
extern "C" void phxAccelApplyIopBridge(uint32_t mask);
static int phxfb_zc_home_snapshot_sysctl SYSCTL_HANDLER_ARGS;
static int phxfb_zc_policy_snapshot_sysctl SYSCTL_HANDLER_ARGS;
static int phxfb_m2_boot_mode_sysctl SYSCTL_HANDLER_ARGS;
SYSCTL_PROC(_debug, OID_AUTO, phxfb_m2_boot_mode, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 0,
            phxfb_m2_boot_mode_sysctl, "I", "effective PhxAMDFB M2 boot policy mode");
SYSCTL_PROC(_debug, OID_AUTO, phxfb_zc_policy, CTLTYPE_OPAQUE | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 0,
            phxfb_zc_policy_snapshot_sysctl, "S,PhxAccelZcSnapshot", "zero-copy policy rescue, fault, effective and transition snapshot");
// The coherent HOME snapshot (opaque, authoritative) plus scalar mirrors.  The scalar reads are
// only valid when the epoch is the same before and after them; the opaque snapshot needs no retry.
SYSCTL_PROC(_debug, OID_AUTO, phxfb_zc_home_snapshot, CTLTYPE_OPAQUE | CTLFLAG_RD | CTLFLAG_LOCKED,
            nullptr, 0, phxfb_zc_home_snapshot_sysctl, "S,PhxHomeRequestSnapshot",
            "coherent explicit-disable result: request, generation, state, source and the HOME observation");
SYSCTL_QUAD(_debug, OID_AUTO, phxfb_zc_home_request, CTLFLAG_RD | CTLFLAG_LOCKED, &gZcHomeRequestPubId,
            "explicit disable request id (scalar mirror of the opaque snapshot)");
SYSCTL_INT(_debug, OID_AUTO, phxfb_zc_home_state, CTLFLAG_RD | CTLFLAG_LOCKED, &gZcHomeStatePub, 0,
           "explicit disable state: 0 none, 1 pending, 2 complete, 3 failed, 4 unarmed (scalar mirror)");
SYSCTL_INT(_debug, OID_AUTO, phxfb_zc_home_source, CTLFLAG_RD | CTLFLAG_LOCKED, &gZcHomeSourcePub, 0,
           "proof source: 0 none, 1 direct armed HOME, 2 repeated request re-verified (scalar mirror)");
SYSCTL_QUAD(_debug, OID_AUTO, phxfb_zc_home_epoch, CTLFLAG_RD | CTLFLAG_LOCKED, &gZcHomeEpochPub,
            "attempt epoch that produced the explicit-disable observation (scalar mirror)");
SYSCTL_INT(_debug, OID_AUTO, phxfb_zc_home_outcome, CTLFLAG_RD | CTLFLAG_LOCKED, &gZcHomeOutcomePub, 0,
           "explicit-disable outcome: 1 unarmed, 2 already-home, 3 latched, 4 teardown-complete, 5 teardown-incomplete, 6 disable-complete, 7 timeout, 8 invalid");
SYSCTL_UINT(_debug, OID_AUTO, phxfb_zc_home_vmid, CTLFLAG_RD | CTLFLAG_LOCKED, &gZcHomeVmidPub, 0,
            "HUBP_VMID0 read back for the explicit-disable observation (0xffffffff when invalid)");
SYSCTL_INT(_debug, OID_AUTO, phxfb_zc_home_addr_match, CTLFLAG_RD | CTLFLAG_LOCKED, &gZcHomeAddrMatchPub, 0,
           "1 = the programmed HUBP address equalled the expected HOME address (the address itself is never exposed)");
SYSCTL_INT(_debug, OID_AUTO, phxfb_zc_home_observed, CTLFLAG_RD | CTLFLAG_LOCKED, &gZcHomeObservedPub, 0,
           "1 = the explicit disable actually read back the steady HOME state (address, EARLIEST_INUSE, VMID, status, format)");
SYSCTL_INT(_debug, OID_AUTO, phxfb_zc_home_terminal, CTLFLAG_RD | CTLFLAG_LOCKED, &gZcHomeTerminalPub, 0,
           "1 = copy-present-safe terminal: disable-complete or re-verified already-home, never bare unarmed");
SYSCTL_INT(_debug, OID_AUTO, phxfb_zc_home_flags, CTLFLAG_RD | CTLFLAG_LOCKED, &gZcHomeFlagsPub, 0,
           "HOME evidence flags (see phx_dcn_home.h: armed/address/earliest/pending/update/vmid/format/flip/teardown/gate/observed/pins/never-armed/retained)");
SYSCTL_PROC(_debug, OID_AUTO, phxfb_zerocopy, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, nullptr, 0,
            phxfb_zerocopy_sysctl, "I",
            "1 = allow opt-in DCN VMID flat-page-table scanout; 0 = immediate HOME return and CPU-copy fallback");
SYSCTL_QUAD(_debug, OID_AUTO, phxfb_zc_flips, CTLFLAG_RD | CTLFLAG_LOCKED, &gZcFlips, "DCN zero-copy scanout flips issued");
SYSCTL_QUAD(_debug, OID_AUTO, phxfb_zc_last_w, CTLFLAG_RD | CTLFLAG_LOCKED, &gZcLastW, "width of the most recent zero-copy flip surface");
SYSCTL_QUAD(_debug, OID_AUTO, phxfb_zc_last_h, CTLFLAG_RD | CTLFLAG_LOCKED, &gZcLastH, "height of the most recent zero-copy flip surface");
SYSCTL_QUAD(_debug, OID_AUTO, phxfb_zc_last_pitch, CTLFLAG_RD | CTLFLAG_LOCKED, &gZcLastPitch, "row bytes of the most recent zero-copy flip surface");
SYSCTL_QUAD(_debug, OID_AUTO, phxfb_zc_scaled_attempts, CTLFLAG_RD | CTLFLAG_LOCKED, &gZcScaledAttempts, "zero-copy flips whose surface width/height differed from the panel raster");
SYSCTL_QUAD(_debug, OID_AUTO, phxfb_zc_faults, CTLFLAG_RD | CTLFLAG_LOCKED, &gZcFaults, "DCN VM faults observed by zero-copy scanout");
SYSCTL_QUAD(_debug, OID_AUTO, phxfb_zc_fallbacks, CTLFLAG_RD | CTLFLAG_LOCKED, &gZcFallbacks, "zero-copy scanout requests refused");
SYSCTL_QUAD(_debug, OID_AUTO, phxfb_zc_not_ready_aperture, CTLFLAG_RD | CTLFLAG_LOCKED, &gZcNotReadyAperture, "native requests refused after aperture changed");
SYSCTL_QUAD(_debug, OID_AUTO, phxfb_zc_not_ready_geometry, CTLFLAG_RD | CTLFLAG_LOCKED, &gZcNotReadyGeometry, "native requests refused by HUBP geometry checks");
SYSCTL_QUAD(_debug, OID_AUTO, phxfb_zc_scaled_wake_deferred, CTLFLAG_RD | CTLFLAG_LOCKED, &gZcScaledWakeDeferred, "native wake frames skipped while an owned scaled front remains latched");
SYSCTL_QUAD(_debug, OID_AUTO, phxfb_zc_not_ready_peer, CTLFLAG_RD | CTLFLAG_LOCKED, &gZcNotReadyPeer, "native requests refused by HUBP peer checks");
SYSCTL_QUAD(_debug, OID_AUTO, phxfb_zc_not_ready_flip_read, CTLFLAG_RD | CTLFLAG_LOCKED, &gZcNotReadyFlipRead, "native requests refused after an invalid flip control read");
SYSCTL_QUAD(_debug, OID_AUTO, phxfb_zc_not_ready_pending, CTLFLAG_RD | CTLFLAG_LOCKED, &gZcNotReadyPending, "native requests refused after an unsuccessful current latch wait");
SYSCTL_QUAD(_debug, OID_AUTO, phxfb_zc_not_ready_scaled_home, CTLFLAG_RD | CTLFLAG_LOCKED, &gZcNotReadyScaledHome, "scaled requests refused when native HOME failed");
SYSCTL_QUAD(_debug, OID_AUTO, phxfb_zc_home_pending_confirmed, CTLFLAG_RD | CTLFLAG_LOCKED, &gZcHomePendingConfirmed, "pending native latches observed by the current latch wait during HOME");
SYSCTL_QUAD(_debug, OID_AUTO, phxfb_zc_home_pending_unconfirmed, CTLFLAG_RD | CTLFLAG_LOCKED, &gZcHomePendingUnconfirmed, "pending native frames displaced without latch evidence by confirmed HOME");
SYSCTL_QUAD(_debug, OID_AUTO, phxfb_zc_reuses, CTLFLAG_RD | CTLFLAG_LOCKED, &gZcReuses, "DCN zero-copy VMID slots safely recycled via MMHUB TLB flush");
SYSCTL_QUAD(_debug, OID_AUTO, phxfb_zc_tlb_flushes, CTLFLAG_RD | CTLFLAG_LOCKED, &gZcTlbFlushes, "MMHUB ENG16 TLB invalidations completed for DCN zero-copy");
SYSCTL_QUAD(_debug, OID_AUTO, phxfb_zc_pending_waits, CTLFLAG_RD | CTLFLAG_LOCKED, &gZcPendingWaits, "DCN zero-copy flips that waited for a prior flip to latch");
SYSCTL_QUAD(_debug, OID_AUTO, phxfb_zc_presented, CTLFLAG_RD | CTLFLAG_LOCKED, &gZcPresented, "frames whose own HUBP latch was confirmed and accepted by the surface fence");
SYSCTL_QUAD(_debug, OID_AUTO, phxfb_zc_present_unconfirmed, CTLFLAG_RD | CTLFLAG_LOCKED, &gZcPresentUnconfirmed, "programmed frames displaced before their latch could be confirmed (never reported Presented)");
SYSCTL_QUAD(_debug, OID_AUTO, phxfb_zc_present_refused, CTLFLAG_RD | CTLFLAG_LOCKED, &gZcPresentRefused, "latch confirmations the PhxBringup fence refused (stale version/backing/object)");
SYSCTL_QUAD(_debug, OID_AUTO, phxfb_zc_present_unresolved, CTLFLAG_RD | CTLFLAG_LOCKED, &gZcPresentUnresolved, "flips with no composited shared version to attach Presented evidence to");
SYSCTL_QUAD(_debug, OID_AUTO, phxfb_zc_lease_acquired, CTLFLAG_RD | CTLFLAG_LOCKED, &gZcLeaseAcquired, "DCN flips that pinned the canonical PhxBringup backing");
SYSCTL_QUAD(_debug, OID_AUTO, phxfb_zc_lease_refused, CTLFLAG_RD | CTLFLAG_LOCKED, &gZcLeaseRefused, "DCN flips whose registry pin was refused (flip carries no Presented evidence)");
SYSCTL_QUAD(_debug, OID_AUTO, phxfb_zc_page_mismatch, CTLFLAG_RD | CTLFLAG_LOCKED, &gZcPageMismatch, "registry pages that differed from the display descriptor's (flip refused)");
SYSCTL_QUAD(_debug, OID_AUTO, phxfb_zc_lease_released, CTLFLAG_RD | CTLFLAG_LOCKED, &gZcLeaseReleased, "backing pins released after a confirmed latch or HOME");
SYSCTL_INT(_debug, OID_AUTO, phxfb_zc_lease_last_err, CTLFLAG_RD | CTLFLAG_LOCKED, &gZcLeaseLastErr, 0,
           "last backing-lease refusal: 0 ok, e.status, 100 call failed, 101 no lease, 102 no backingRef, 103 page mismatch, 104 backingRef mismatch, 105 precondition");
SYSCTL_QUAD(_debug, OID_AUTO, phxfb_zc_lease_req_pages, CTLFLAG_RD | CTLFLAG_LOCKED, &gZcLeaseReqPages,
            "scanout pages this framebuffer asked the registry to pin (last acquire)");
SYSCTL_QUAD(_debug, OID_AUTO, phxfb_zc_lease_acq_pages, CTLFLAG_RD | CTLFLAG_LOCKED, &gZcLeaseAcqPages,
            "scanout pages the registry answered for the last acquire");
SYSCTL_QUAD(_debug, OID_AUTO, phxfb_zc_scaled_no_present, CTLFLAG_RD | CTLFLAG_LOCKED, &gZcScaledNoPresent,
            "scaled frames refused because the transaction carried no Present (backingRef/seq) evidence");
SYSCTL_QUAD(_debug, OID_AUTO, phxfb_zc_scaled_scan_only, CTLFLAG_RD | CTLFLAG_LOCKED, &gZcScaledScanOnly,
            "scaled frames handed with no pending composited version (repeat/already-presented frame; scanned without Presented evidence)");
SYSCTL_INT(_debug, OID_AUTO, phxfb_zc_scaled_last_adm, CTLFLAG_RD | CTLFLAG_LOCKED, &gZcScaledLastAdm, 0,
           "last scaled handoff admission (phx::hidpi::present::Admission)");
SYSCTL_INT(_debug, OID_AUTO, phxfb_zc_scaled_last_tx, CTLFLAG_RD | CTLFLAG_LOCKED, &gZcScaledLastTx, 0,
           "last scaled handoff transaction status (phx::hidpi::scanout::Tx)");
// First-failure diagnostics: only a real transaction failure (not NoFrame/Off) writes these, so
// the failing admission, Tx, stage and detail survive the retry that would otherwise overwrite
// the Last* pair. failedStage is the stage recover() preserved before moving to home.
SYSCTL_INT(_debug, OID_AUTO, phxfb_zc_scaled_fail_adm, CTLFLAG_RD | CTLFLAG_LOCKED, &gZcScaledFailAdm, 0,
           "first scaled handoff failure: admission code (phx::hidpi::present::Admission)");
SYSCTL_INT(_debug, OID_AUTO, phxfb_zc_scaled_fail_tx, CTLFLAG_RD | CTLFLAG_LOCKED, &gZcScaledFailTx, 0,
           "first scaled handoff failure: transaction status (phx::hidpi::scanout::Tx)");
SYSCTL_INT(_debug, OID_AUTO, phxfb_zc_scaled_fail_stage, CTLFLAG_RD | CTLFLAG_LOCKED, &gZcScaledFailStage, 0,
           "first scaled handoff failure: failed stage (failedStage, or stage when none was recorded)");
SYSCTL_UINT(_debug, OID_AUTO, phxfb_zc_scaled_fail_detail, CTLFLAG_RD | CTLFLAG_LOCKED, &gZcScaledFailDetail, 0,
            "first scaled handoff failure: stage-specific detail (register words or sub-step)");
// Opt-in old-front observation. RW 0/1 starts/stops a bounded window; the RO mirrors and the opaque dump are
// read-only. The dump is struct phx::zcobs::Dump (40-byte header + 64*56-byte events, little-endian).
SYSCTL_PROC(_debug, OID_AUTO, phxfb_zc_obs, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, nullptr, 0,
            phxfb_zc_obs_sysctl, "I",
            "1 = record the next old-front replace/release/HOME window (opaque ids only); 0 = stop");
SYSCTL_PROC(_debug, OID_AUTO, phxfb_zc_obs_dump, CTLTYPE_OPAQUE | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 0,
            phxfb_zc_obs_dump_sysctl, "S,PhxZcObsDump",
            "bounded old-front observation window (header + events; see phx_zc_obs.h)");
SYSCTL_QUAD(_debug, OID_AUTO, phxfb_zc_obs_session, CTLFLAG_RD | CTLFLAG_LOCKED, &gZcObsSessionPub,
            "per-start nonce that binds the observation dump to this boot/load");
SYSCTL_QUAD(_debug, OID_AUTO, phxfb_zc_obs_total, CTLFLAG_RD | CTLFLAG_LOCKED, &gZcObsTotalPub,
            "events recorded in the current opt-in window (including overwritten ones)");
SYSCTL_QUAD(_debug, OID_AUTO, phxfb_zc_obs_dropped, CTLFLAG_RD | CTLFLAG_LOCKED, &gZcObsDroppedPub,
            "events overwritten because the bounded ring was full (must be 0 for a complete window)");
SYSCTL_INT(_debug, OID_AUTO, phxfb_zc_obs_enabled, CTLFLAG_RD | CTLFLAG_LOCKED, &gZcObsEnabledPub, 0,
           "1 = the observation window is currently recording");
SYSCTL_QUAD(_debug, OID_AUTO, phxfb_zc_scaled_handed, CTLFLAG_RD | CTLFLAG_LOCKED, &gZcScaledHanded, "scaled HiDPI frames handed to the DSCL transaction with verified pages");
SYSCTL_QUAD(_debug, OID_AUTO, phxfb_zc_scaled_refused, CTLFLAG_RD | CTLFLAG_LOCKED, &gZcScaledRefused, "scaled HiDPI frames refused (no plan, no pin, no page identity): existing accurate fallback");
// NullMoth P0 drop accounting, one counter per reason: no head, display asleep, unsupported format, bad geometry,
// and a latch timeout. A latch timeout is deliberately NOT merged into the fallback total: the frame reached the
// pipe and did not confirm, which is a different fault from a frame the display never programmed.
SYSCTL_QUAD(_debug, OID_AUTO, phxfb_zc_drop_no_head, CTLFLAG_RD | CTLFLAG_LOCKED, &gZcDropNoHead, "frames dropped because the head is not present");
SYSCTL_QUAD(_debug, OID_AUTO, phxfb_zc_drop_asleep, CTLFLAG_RD | CTLFLAG_LOCKED, &gZcDropAsleep, "frames dropped because the display is asleep (dark, not an error)");
SYSCTL_QUAD(_debug, OID_AUTO, phxfb_zc_drop_format, CTLFLAG_RD | CTLFLAG_LOCKED, &gZcDropFormat, "frames dropped for an unscannable pixel format");
SYSCTL_QUAD(_debug, OID_AUTO, phxfb_zc_drop_geometry, CTLFLAG_RD | CTLFLAG_LOCKED, &gZcDropGeometry, "frames dropped for a geometry that is not this mode's");
SYSCTL_QUAD(_debug, OID_AUTO, phxfb_zc_drop_latch_timeout, CTLFLAG_RD | CTLFLAG_LOCKED, &gZcDropLatchTimeout, "frames programmed whose own latch never confirmed (counted separately from fallbacks)");
SYSCTL_QUAD(_debug, OID_AUTO, phxfb_zc_scaled_release_deferred, CTLFLAG_RD | CTLFLAG_LOCKED, &gZcScaledReleaseDeferred, "scaled leases retained because a latch was unconfirmed or the lock was held; a confirmed HOME releases them");
SYSCTL_QUAD(_debug, OID_AUTO, phxfb_zc_scaled_release_untouched, CTLFLAG_RD | CTLFLAG_LOCKED, &gZcScaledReleaseUntouched, "scaled pins returned because the transaction proved it never wrote a flip");
SYSCTL_INT(_debug, OID_AUTO, phxfb_zc_last_status, CTLFLAG_RD | CTLFLAG_LOCKED, &gZcLastStatus, 0, "last zero-copy flip status");
SYSCTL_UINT(_debug, OID_AUTO, phxfb_zc_last_fmt, CTLFLAG_RD | CTLFLAG_LOCKED, &gZcLastFmt, 0, "last zero-copy request pixelFormat");
SYSCTL_PROC(_debug, OID_AUTO, phxfb_hwcursor, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, nullptr, 0,
            phxfb_hwcursor_sysctl, "I",
            "1 = enable opt-in DCN 3.1.4 hardware cursor while zero-copy is active; 0 = disable HW cursor (SW fallback)");
SYSCTL_QUAD(_debug, OID_AUTO, phxfb_hwcur_images, CTLFLAG_RD | CTLFLAG_LOCKED, &gCurImages, "DCN hardware cursor images programmed");
SYSCTL_QUAD(_debug, OID_AUTO, phxfb_hwcur_moves, CTLFLAG_RD | CTLFLAG_LOCKED, &gCurMoves, "DCN hardware cursor state updates");
SYSCTL_QUAD(_debug, OID_AUTO, phxfb_hwcur_errors, CTLFLAG_RD | CTLFLAG_LOCKED, &gCurErrors, "DCN hardware cursor fallback or programming errors");

// The VBL tick. XNU's timer coalescing moves a kernel deadline by up to an eighth of its delay, at most 1 ms, so a
// 120 Hz tick could land anywhere in the first millisecond after the vblank it stands for. The system-critical urgency
// that is never moved is not exported to kexts (thread_call_enter_delayed_with_leeway), so the tick is armed 1.5 ms
// early and re-armed for its deadline from there, each stage with an eighth of the previous slop, until less than
// 50 us remain (debug.phxfb_vbl_staged, 0 = one plain deadline). The lateness of each tick is summed for the
// measurements, and nvrm-accel.cpp times its presents against the last tick (gPhxVblLastAbs, gPhxFrameAbs).
static int gVblStaged = 1;
static int gVblHwPll = 1;
static SInt64 gVblN, gVblLateUsSum, gVblLateUsMax, gVblHwLocked, gVblHwHold;
uint64_t gPhxVblLastAbs, gPhxFrameAbs;
volatile uint64_t gPhxVblSeq;   // ticks so far, counted before the handlers run: the display pipe completes on the next one
enum { kPhxHeads = 5 };
uint64_t gPhxExtraVblLastAbs[kPhxHeads], gPhxExtraFrameAbs[kPhxHeads];
volatile uint64_t gPhxExtraVblSeq[kPhxHeads];
SYSCTL_INT(_debug, OID_AUTO, phxfb_vbl_staged, CTLFLAG_RW | CTLFLAG_LOCKED, &gVblStaged, 0,
           "1 = the VBL tick is armed early and re-armed until its deadline (little coalescing slop), 0 = one plain deadline");
SYSCTL_INT(_debug, OID_AUTO, phxfb_vbl_hw_pll, CTLFLAG_RW | CTLFLAG_LOCKED, &gVblHwPll, 0,
           "1 = phase-lock VBL deadlines to live DCN 3.1.4 OTG_STATUS_POSITION (blankEnd + 12 lines), 0 = free-running software period");
SYSCTL_QUAD(_debug, OID_AUTO, phxfb_vbl_n, CTLFLAG_RD | CTLFLAG_LOCKED, &gVblN, "VBL ticks fired");
SYSCTL_QUAD(_debug, OID_AUTO, phxfb_vbl_hw_locked, CTLFLAG_RD | CTLFLAG_LOCKED, &gVblHwLocked, "VBL deadlines phase-aligned to DCN OTG_STATUS_POSITION");
SYSCTL_QUAD(_debug, OID_AUTO, phxfb_vbl_hw_hold, CTLFLAG_RD | CTLFLAG_LOCKED, &gVblHwHold, "async zero-copy completions held one extra VBL because HUBP0 kFlipPending was still set");
SYSCTL_QUAD(_debug, OID_AUTO, phxfb_vbl_late_us_sum, CTLFLAG_RW | CTLFLAG_LOCKED, &gVblLateUsSum, "microseconds the VBL ticks fired past their deadlines, summed");
SYSCTL_QUAD(_debug, OID_AUTO, phxfb_vbl_late_us_max, CTLFLAG_RW | CTLFLAG_LOCKED, &gVblLateUsMax, "the latest VBL tick, microseconds past its deadline (writable: 0 restarts it)");
// The panel's backlight is the display block's PWM (DCN 3.1.4 PWRSEQ0, segment 2 base 0x34c0): ACPI's _BCM only asks the
// GPU driver through ATIF (AFN7), and the firmware leaves the PWM on at full duty (period 4000, 12 bits). It is set as
// Linux's panel_cntl does without DMUB: lock the group, write the active count, unlock, wait for the pending update.
// tools/phxctl/phxbl does the same from user space. -phxbloff leaves the panel without a brightness control.
enum : uint32_t { kBlCntl = 0x34c0 + 0x2f19, kBlPeriod = 0x34c0 + 0x2f1b, kBlLock = 0x34c0 + 0x2f1c };
// The firmware runs both PWM generators, PWRSEQ0 and PWRSEQ1 (+0x6c), at full duty, and PWRSEQ0 alone left the panel's
// brightness as it was (2026-10-25: eDP DPCD 0x721 says the panel follows its PWM pin): both get the level.
static constexpr uint32_t kBlSeqs[] = { 0, 0x2f85 - 0x2f19 };
static constexpr uint32_t kBlMax = 1024;   // the brightness parameter's range
// Item #38: the state machine's bounds. A user target is never 0 (0 is the
// transient blank/sleep level); adoption of an unreadable/dark PWM falls back
// to a safe non-zero level instead of propagating black.
static constexpr uint32_t kBlMinUser = 1;
static constexpr uint32_t kBlDefaultUser = kBlMax / 2;
// Perceptual Gamma-2.2 PWM backlight curve toggle: 1 = Gamma-2.2 (default), 0 = legacy linear rollback.
// Boot-arg `-phxbllinear` forces linear from boot; sysctl `debug.phxfb_bl_gamma=0|1` toggles live.
static int gPhxBlGamma = 1;
SYSCTL_INT(_debug, OID_AUTO, phxfb_bl_gamma, CTLFLAG_RW | CTLFLAG_LOCKED, &gPhxBlGamma, 0,
           "Backlight PWM curve: 1 = perceptual Gamma-2.2 with anti-flicker floor (default), 0 = legacy linear");
static inline phx::backlight::CurveMode phxBlActiveCurve() {
    return __atomic_load_n(&gPhxBlGamma, __ATOMIC_RELAXED) != 0
               ? phx::backlight::CurveMode::kGamma22
               : phx::backlight::CurveMode::kLinear;
}
static IOService *phxBacklightCreate(PhxAMDFB *fb);

static struct sysctl_oid *const kFbOids[] = { &sysctl__debug_phxfb_alias,
                                              &sysctl__debug_phxfb_10bit,
                                              &sysctl__debug_phxfb_10bit_notifies,
                                              &sysctl__debug_phxfb_drr,
                                              &sysctl__debug_phxfb_reprobe,
                                              &sysctl__debug_phxfb_zerocopy,
                                              &sysctl__debug_phxfb_zc_async,
                                              &sysctl__debug_phxfb_zc_flips, &sysctl__debug_phxfb_zc_faults,
                                              &sysctl__debug_phxfb_zc_fallbacks, &sysctl__debug_phxfb_zc_reuses,
                                              &sysctl__debug_phxfb_zc_tlb_flushes, &sysctl__debug_phxfb_zc_pending_waits,
                                              &sysctl__debug_phxfb_zc_not_ready_aperture,
                                              &sysctl__debug_phxfb_zc_not_ready_geometry,
                                              &sysctl__debug_phxfb_zc_scaled_wake_deferred,
                                              &sysctl__debug_phxfb_zc_not_ready_peer,
                                              &sysctl__debug_phxfb_zc_not_ready_flip_read,
                                              &sysctl__debug_phxfb_zc_not_ready_pending,
                                              &sysctl__debug_phxfb_zc_not_ready_scaled_home,
                                              &sysctl__debug_phxfb_zc_home_pending_confirmed,
                                              &sysctl__debug_phxfb_zc_home_pending_unconfirmed,
                                              &sysctl__debug_phxfb_zc_presented,
                                              &sysctl__debug_phxfb_zc_present_unconfirmed,
                                              &sysctl__debug_phxfb_zc_present_refused,
                                              &sysctl__debug_phxfb_zc_present_unresolved,
                                              &sysctl__debug_phxfb_zc_lease_acquired,
                                              &sysctl__debug_phxfb_zc_lease_refused,
                                              &sysctl__debug_phxfb_zc_page_mismatch,
                                              &sysctl__debug_phxfb_zc_lease_released,
                                              &sysctl__debug_phxfb_zc_lease_last_err,
                                              &sysctl__debug_phxfb_zc_lease_req_pages,
                                              &sysctl__debug_phxfb_zc_lease_acq_pages,
                                              &sysctl__debug_phxfb_zc_scaled_no_present,
                                              &sysctl__debug_phxfb_zc_scaled_scan_only,
                                              &sysctl__debug_phxfb_zc_scaled_last_adm,
                                              &sysctl__debug_phxfb_zc_scaled_last_tx,
                                              &sysctl__debug_phxfb_zc_scaled_fail_adm,
                                              &sysctl__debug_phxfb_zc_scaled_fail_tx,
                                              &sysctl__debug_phxfb_zc_scaled_fail_stage,
                                              &sysctl__debug_phxfb_zc_scaled_fail_detail,
                                              &sysctl__debug_phxfb_zc_last_w, &sysctl__debug_phxfb_zc_last_h,
                                              &sysctl__debug_phxfb_zc_last_pitch,
                                              &sysctl__debug_phxfb_zc_scaled_attempts,
                                              &sysctl__debug_phxfb_zc_obs,
                                              &sysctl__debug_phxfb_zc_obs_dump,
                                              &sysctl__debug_phxfb_zc_obs_session,
                                              &sysctl__debug_phxfb_zc_obs_total,
                                              &sysctl__debug_phxfb_zc_obs_dropped,
                                              &sysctl__debug_phxfb_zc_obs_enabled,
                                              &sysctl__debug_phxfb_zc_scaled_handed,
                                              &sysctl__debug_phxfb_zc_scaled_refused,
                                              &sysctl__debug_phxfb_zc_drop_no_head,
                                              &sysctl__debug_phxfb_zc_drop_asleep,
                                              &sysctl__debug_phxfb_zc_drop_format,
                                              &sysctl__debug_phxfb_zc_drop_geometry,
                                              &sysctl__debug_phxfb_zc_drop_latch_timeout,
                                              &sysctl__debug_phxfb_zc_scaled_release_deferred,
                                              &sysctl__debug_phxfb_zc_scaled_release_untouched,
                                              &sysctl__debug_phxfb_zc_last_status, &sysctl__debug_phxfb_zc_last_fmt,
                                              &sysctl__debug_phxfb_hwcursor, &sysctl__debug_phxfb_hwcur_images,
                                              &sysctl__debug_phxfb_zc_home_snapshot,
                                              &sysctl__debug_phxfb_m2_boot_mode,
                                              &sysctl__debug_phxfb_zc_home_request,
                                              &sysctl__debug_phxfb_zc_home_state,
                                              &sysctl__debug_phxfb_zc_home_source,
                                              &sysctl__debug_phxfb_zc_home_epoch,
                                              &sysctl__debug_phxfb_zc_home_outcome,
                                              &sysctl__debug_phxfb_zc_home_vmid,
                                              &sysctl__debug_phxfb_zc_home_addr_match,
                                              &sysctl__debug_phxfb_zc_home_observed,
                                              &sysctl__debug_phxfb_zc_home_terminal,
                                              &sysctl__debug_phxfb_zc_home_flags,
                                              &sysctl__debug_phxfb_hwcur_moves, &sysctl__debug_phxfb_hwcur_errors,
                                              &sysctl__debug_phxfb_vbl_staged,
                                              &sysctl__debug_phxfb_vbl_hw_pll,
                                              &sysctl__debug_phxfb_vbl_n,
                                              &sysctl__debug_phxfb_vbl_hw_locked,
                                              &sysctl__debug_phxfb_vbl_hw_hold,
                                              &sysctl__debug_phxfb_vbl_late_us_sum,
                                              &sysctl__debug_phxfb_vbl_late_us_max,
                                              &sysctl__debug_phxfb_bl_gamma };
static bool gFbSysctl;

// The class name carries "AMD": CoreDisplay tells the GPU vendor from the framebuffer's class name (Intel, AMD, NVDA,
// AppleParavirt), and for any other name it turns IOPresentment off, which left the panel on the software compositor
// with the Metal compositor up for the accelerator (GetGPUVendorForFramebufferService -> 1, 2026-10-20).
// MMIO trampolines for the DCN transaction: it is IOKit-free, so the framebuffer supplies
// the register access. A read or write outside the mapped window fails rather than faults.
static bool dcnMmioRead(void *ctx, uint32_t reg, uint32_t &value);
static bool dcnMmioWrite(void *ctx, uint32_t reg, uint32_t value);
static void dcnDelayUs(void *, uint32_t us);
static bool hiDpiTrialRequested();

class PhxAMDFB : public IOFramebuffer {
    OSDeclareDefaultStructors(PhxAMDFB)
    IOPCIDevice *fPCI = nullptr;
    IOMemoryMap *fSurfMap = nullptr;   // write-combined CPU view of the scan-out surface through the BAR
    // The same surface through its system-RAM address: the 780M's VRAM is a carve-out of system memory, and amdgpu maps
    // it there on APUs rather than through the BAR. Through the BAR a 2560x1600 frame took ~110 ms to copy (~7 fps, the
    // whole desktop lagged, 2026-10-20). This view comes out write-back although it asks for write-combined (frames
    // copied with plain stores stayed in the CPU cache: stripes), so the display pipe writes it with non-temporal stores.
    IOMemoryMap *fAliasMap = nullptr;
    IOMemoryMap *fMmio = nullptr;      // BAR5, for the backlight PWM
    IOLock *fZcLock = nullptr;
    IOService *fBacklight = nullptr;   // the brightness parameter handler, named "backlight"
    // Item #38: the persistent user brightness lives only in fBlPower. fBlLock
    // guards it and the snapshot handed to publishBacklightDiag(); it is a
    // separate, non-recursive lock because displayPower() is called with
    // fZcLock held (lock order is always fZcLock -> fBlLock, never the reverse).
    // setProperty() is never called while fBlLock is held.
    IOLock *fBlLock = nullptr;
    phx::backlight::PowerState fBlPower{kBlMinUser, kBlMax, kBlDefaultUser};
    unsigned fAliasTries = 0;    // mapping/pixel verification attempts
    unsigned fAliasWaits = 0;    // metadata waits do not spend verification attempts
    static constexpr unsigned kAliasVerifyLimit = phx780m::kAliasVerifyLimit;
    static constexpr unsigned kAliasWaitLimit = phx780m::kAliasWaitLimit;
    volatile UInt32 fAliasBusy = 0;
    struct Irq { IOFBInterruptProc proc = nullptr; OSObject *target = nullptr; void *ref = nullptr; };
    Irq fVbl[4], fConnect;   // IOFramebuffer itself and, when it asks, IOAccelDisplayPipe each register a VBL handler
    IOTimerEventSource *fVblTimer = nullptr;
    IOWorkLoop *fVblWorkLoop = nullptr;
    uint64_t fVblNext = 0;
    volatile bool fStopping = false;
    bool fBeside = false;   // another framebuffer (the firmware's IONDRV one) already drives this GPU: not the console
    IOPhysicalAddress fBase = 0;
    uint32_t fWidth = 0, fHeight = 0, fRowBytes = 0;
    // The BAR that holds the console pixels. A scaled backing is handed out as a disjoint slice
    // high in this same BAR (phx_hidpi_modes.h), so its length is the hard bound on the aperture.
    uint64_t fConsoleBarBytes = 0;
    // The system aperture published to IOFramebuffer. Native/raster-bound modes keep offset 0 and
    // the console span byte for byte; a scaled mode moves both getApertureRange and getVRAMRange
    // to the disjoint slice so IOGraphicsFamily::doSetup() sees apertureVA - vramVA == 0.
    uint64_t fApertureOffset = 0;
    uint64_t fApertureBytes = 0;   // 0 until start() publishes the first span
    bool fApertureScaled = false;
    struct ZcSlot {
        OSObject *surface = nullptr;
        IOMemoryDescriptor *memory = nullptr;
        IOBufferMemoryDescriptor *pageTable = nullptr;
        uint64_t *pageTableKva = nullptr;
        uint64_t pageTablePhys = 0;
        uint32_t surfaceID = 0;
        uint32_t pixelFormat = 0;
        uint64_t lastUseSeq = 0;
        uint32_t expectedContext[phx::dcnzc::kContextFieldCount]{};
        bool prepared = false;
        bool active = false;
        bool contextReady = false;
        bool contextOwned = false;
    };
    ZcSlot fZcSlots[phx::dcnzc::kSlotCount]{};
    // Scratch for the registry's physical page list (kMaxScanoutPages * 8 = 64 KiB): too large for the kernel
    // stack, allocated once and reused under fZcLock.
    IOBufferMemoryDescriptor *fZcPhysBuf = nullptr;
    uint64_t *fZcPhysPages = nullptr;
    // The scaled desktop's PTEs, built from the same registry pages. Kept apart from any slot's table so the
    // native path and a scaled frame can never share a half-written table.
    IOBufferMemoryDescriptor *fZcScaledBuf = nullptr;
    uint64_t *fZcScaledTable = nullptr;
    phx::dcnzc::ApertureSnapshot fZcAperture{};
    uint64_t fZcHomeAddr = 0;
    uint64_t fZcUseSeq = 0;
    uint32_t fZcOrigSysLow = 0, fZcOrigSysHigh = 0, fZcOrigL1Tlb = 0;
    uint32_t fZcOrigSurfCfg = 0, fZcOrigCnvcFmt = 0;
    uint32_t fZcVmidsConsumed = 0;
    int fZcFrontSlot = -1;
    bool fZcArmed = false, fZcTripped = false;
    phx::dcnzc::HomeCoordinator fZcHomeCoordinator;   // explicit-disable result, under fZcLock
    // The HOME address/format of the last completed explicit disable.  It is
    // retained only for the same gate-off generation, so a repeated disable
    // can re-read the latch instead of borrowing an older observation; every
    // re-enable/reset/power transition clears it.
    uint64_t fZcRetainedHomeAddr = 0;
    uint32_t fZcRetainedHomeFmt = 0;
    // The frame this driver programmed but has not yet confirmed latched. It stays pending (and its slot/backing
    // stay retained) until latchConfirmed() sees HUBP's programmed address/VMID agree with EARLIEST_INUSE and the
    // pending bit clear; only then is it reported. A HOME return, recycle or replacement first tries once more,
    // then DROPS the evidence -- an unconfirmed frame is never reported Presented.
    struct ZcPendingPresent {
        uint64_t seq = 0;
        uint64_t address = 0;
        uint32_t surfaceID = 0, plane = 0, head = 0, backingRef = 0, vmid = 0;
        void *identity = nullptr;
        uint64_t lease = 0;   // the PhxBringup pin over this exact backing (0 = unshared/legacy)
        bool valid = false;
    };
    ZcPendingPresent fZcPending;
    // The pin over the frame currently on the pipe. It moves here only when a NEW frame's latch is confirmed, so
    // the backing of the frame being replaced is not freed while the display can still be scanning it. HOME
    // (confirmed) is the other safe point: after it, no slot frame is scanned and every pin is released.
    uint64_t fZcFrontLease = 0;
    uint32_t fZcFrontLeaseHead = 0;
    uint32_t fZcFrontObs = 0;   // opaque observation id of the front whose pin fZcFrontLease holds
    // Scaled leases accepted by #29, each with the head it is pinned for. The transaction never names a head; this
    // ring is how a release reaches the right one. Guarded by fZcLock (the thunk takes it).
    phx::dcnzc::LeaseRing fZcScaledLeases;
    // Pins whose frame was displaced without a confirmed latch. They are not released on trust; a confirmed HOME
    // is what proves the pipe no longer reads them.
    static constexpr uint32_t kZcOrphanLeases = 8;
    uint64_t fZcOrphanLease[kZcOrphanLeases]{};
    uint32_t fZcOrphanHead[kZcOrphanLeases]{};
    uint32_t fZcOrphanPos = 0;
    uint64_t fZcLatchToken = 0;
    IOBufferMemoryDescriptor *fCurBuf = nullptr;
    uint32_t *fCurKva = nullptr;
    IOMemoryMap *fCurVramMap = nullptr;
    volatile uint32_t *fCurVramKva = nullptr;
    bool fCurVramReady = false;
    uint64_t fCurPtes[phx::dcncur::kCursorTotalPages]{};
    uint32_t *fCurScratch = nullptr;
    uint32_t fCurBufIdx = 0;
    uint32_t fCurWidth = 0, fCurHeight = 0;
    uint32_t fCurPitchPixels = 0, fCurHwPitch = 0, fCurLpc = 0;
    // Read-only live diagnostics ("PhxFBHwCurDiag"). The image statistics are captured when a new
    // cursor image is installed; the register fields are plain stores recorded by the programming
    // path. The property is refreshed only from setCursorImage()/hwCursorGateSet(), never from
    // setCursorState()'s move hot path.
    phx::dcncur::CursorImageStats fCurDiagStats{};
    bool fCurDiagValid = false;
    uint32_t fCurDiagPitch = 0;
    uint32_t fCurDiagPriorCnvc = 0;
    uint32_t fCurDiagWroteCnvc = 0;
    uint32_t fCurDiagWroteHubp = 0;
    uint32_t fCurDiagPriorHubpCntl = 0;
    uint32_t fCurDiagWroteHubpCntl = 0;
    uint32_t fCurDiagCur0Ttu0 = 0;
    uint32_t fCurDiagCur0Ttu1 = 0;
    bool fCurDiagTtuRepair = false;
    uint32_t fCurDiagSlot = 0;
    uint32_t fCurDiagBuf = 0;
    uint64_t fCurDiagVa = 0;
    int32_t fCurX = 0, fCurY = 0;
    bool fCurBufReady = false;
    bool fCurVisible = false, fCurHasImage = false, fCurHwEnabled = false, fCurTripped = false;
    // HUBP cursor-requestor (TTU) repair state, under fZcLock. fCurTtuSaved keeps the first
    // GOP/firmware values of the six deadline registers so every disable can restore them
    // bit-for-bit; fCurTtuApplied means those values have been overwritten and still need
    // restoring. See phx_dcn_cursor.h's TTU block for the full rationale.
    phx::dcncur::TtuValues fCurTtuSaved{};
    bool fCurTtuSavedValid = false;
    bool fCurTtuApplied = false;
    bool fHiRes = false;
    // HiDPI mode catalogue (default off). The scaled mode is registered only with a verified
    // scaler path and a producer; the native and 2x modes are always published.
    static constexpr bool kDcnScalerPathVerified = true;
    phx::hidpi::scanout::Session fScanout;
    phx::hidpi::present::Adapter fHiDpi;
    IOBufferMemoryDescriptor *fHiDpiTable = nullptr;
    bool fHiDpiTrial = false;
    // Last PhxFBHiDpiResumePending value published to IORegistry. The property is a live view
    // of fHiDpi.resumed(): that bit clears on the first admitted post-wake frame and on end(),
    // not only on a power transition, so it is refreshed wherever it can change.
    bool fHiDpiResumePub = false;
    uint64_t fHiDpiWakeDeadline = 0;
    phx::hidpi::PanelInfo fPanelInfo{};
    phx::hidpi::Limits fModeLimits{};
    phx::hidpi::ModeSet fModes{};
    bool fModesReady = false, fPanelMeasured = false;
    static constexpr uint64_t kFrameNs = 16666667ull;   // 60 Hz, when the refresh cannot be measured
    uint64_t fFrameNs = kFrameNs;
    uint32_t fRefreshMilliHz = 60000, fHTotal = 0, fVTotal = 0;
    // Item #81: the firmware's original timing, never overwritten by a DRR switch. The mode
    // catalogue and detailed-timing validation always describe this native timing plus any
    // refresh options; fRefreshMilliHz/fVTotal/fPanelTiming.vTotal are the active state.
    uint32_t fNativeRefreshMilliHz = 0, fNativeHTotal = 0, fNativeVTotal = 0;
    phx::PanelTiming fPanelTiming = {};
    bool fPanelTimingValid = false;
    uint16_t fPanelWidthMm = 0, fPanelHeightMm = 0;
    phx_machine_quirk_t fMachineQuirk{};
    bool fMachineQuirkMatched = false;
    bool fPanelSizeUsedQuirk = false;
    volatile bool fPanelSizeNotifyPending = false;
    volatile bool fDrrNotifyPending = false;
    volatile bool fDrrRollbackOk = true;
    volatile int fDrrLastStatus = (int)phx::drr::kOk;
    volatile uint32_t fDrrLastFrames = 0;
    uintptr_t fGammaScale[3] = { 0x10000, 0x10000, 0x10000 };
    // Item #47: the active IOFramebuffer depth index. 0 is the origin/main ARGB8888 path; 1 is
    // the opt-in 30-bit ARGB2101010 mode. Guarded by fZcLock on writes, atomic on reads.
    IOIndex fActiveDepth = phx::fb10::kDepth8;
    phx::dc314::DeepColorState fTenBitSnap{};
    bool fTenBitApplied = false;
    uint32_t fTenBitRefusal = phx::dc314::kOk;
    // Item #47 Stage 5A: the last DCN register snapshot, captured under fZcLock (start and every
    // setDisplayMode) and published lock-free from publishTenBitState(). Keeping the values cached
    // means the sysctl thread never touches MMIO to answer a telemetry read.
    volatile uint32_t fDcnHubpFmt = 0, fDcnCnvcFmt = 0, fDcnFmtCtl = 0;
    volatile uint32_t fDcnDpPixFmt = 0, fDcnDpMsa = 0, fDcnDpVidStream = 0, fDcnPixclkResync = 0;
    volatile uint32_t fDcnDpLink = 0;   // DP0_DP_LINK_CNTL (all eight captured registers)
    volatile bool fDcnSnapValid = false;
    // Set once enableController-equivalent startup completed (start() published the mode); the
    // refresh notification is only ever delivered for a started, not-stopping framebuffer.
    volatile bool fStarted = false;
    static constexpr unsigned kBootHoldSec = 120;   // the boot daemon releases it sooner (debug.phxfb_hold=0)
    // The accelerator is NullMoth's, written against an NVIDIA RM: it backs each IOAccel surface with "VRAM" from the
    // framebuffer (nvAllocVram) and a GPU address from the RM (nvGpuVaAlloc/Map). On the 780M nothing on the GPU reads
    // those surfaces -- the display pipe copies finished frames by CPU, and RADV keeps its own GPU addresses in
    // PhxBringup -- so VRAM here is physically contiguous system memory (the 780M has no other kind) and a GPU address
    // is a number from a private range that never enters a page table. Without them every surface_flush WindowServer
    // makes failed ("failed to alloc GART space"), 30 times a second, and no frame reached the panel (2026-10-20).
    static constexpr uint64_t kVaBase = 0x100000000000ull, kVaSize = 1ull << 40, kVramCap = 1024ull << 20;
    IORangeAllocator *fVa = nullptr;
    volatile SInt64 fVramBytes = 0;
    volatile SInt32 fHandles = 0;
    unsigned fRmLogged = 0;
    // VRAM comes from one physically contiguous pool taken at start, while memory is still unfragmented: allocated one
    // by one, a 16 MB surface found no contiguous run hours into a session, and when WindowServer re-allocated its frame
    // on display wake the panel kept the frame from before the display slept (2026-10-21). An allocation is a
    // sub-descriptor of the pool (its handle); past the pool each one is contiguous memory of its own, as before.
    static constexpr uint64_t kPoolTry[3] = { 512ull << 20, 256ull << 20, 128ull << 20 };
    IOBufferMemoryDescriptor *fPool = nullptr;
    IORangeAllocator *fPoolRange = nullptr;
    uint8_t *fPoolKva = nullptr;
    uint64_t fPoolPhys = 0, fPoolBytes = 0;

    volatile uint32_t *zcRegs() const {
        return fMmio ? reinterpret_cast<volatile uint32_t *>(fMmio->getVirtualAddress()) : nullptr;
    }

    uint32_t zcRead(uint32_t reg) const {
        volatile uint32_t *regs = zcRegs();
        return regs && (static_cast<uint64_t>(reg) + 1) * sizeof(uint32_t) <= fMmio->getLength() ? regs[reg] : UINT32_MAX;
    }

    bool zcWrite(uint32_t reg, uint32_t value) {
        volatile uint32_t *regs = zcRegs();
        if (!regs || (static_cast<uint64_t>(reg) + 1) * sizeof(uint32_t) > fMmio->getLength()) return false;
        regs[reg] = value;
        __asm__ __volatile__("mfence" ::: "memory");
        return true;
    }

    uint64_t zcAddress(uint32_t lowReg, uint32_t highReg) const {
        const uint32_t high = zcRead(highReg), low = zcRead(lowReg);
        return (high == UINT32_MAX || low == UINT32_MAX) ? UINT64_MAX :
            (static_cast<uint64_t>(high & 0xffffu) << 32) | low;
    }

    bool zcHubpPeersIdle() const {
        return fMmio && fMmio->getLength() >= phx::dcnzc::kMinMmioBytes &&
            phx::dcnzc::hubpPeersIdle([this](uint32_t reg) { return zcRead(reg); });
    }

    bool zcLockOtg(bool lock) {
        if (lock) {
            const uint32_t state = zcRead(phx::dcnzc::kRegOtgMasterLock);
            const uint32_t flip = zcRead(phx::dcnzc::kRegHubpFlipCtl);
            if (state == UINT32_MAX || flip == UINT32_MAX ||
                (state & phx::dcnzc::kOtgLockReqStatus) || (flip & phx::dcnzc::kFlipUpdateLocked)) return false;
        }
        if (!zcWrite(phx::dcnzc::kRegOtgMasterLock, lock ? 1u : 0u)) return false;
        for (unsigned attempt = 0; attempt < 100; ++attempt) {
            const uint32_t state = zcRead(phx::dcnzc::kRegOtgMasterLock);
            const uint32_t flip = zcRead(phx::dcnzc::kRegHubpFlipCtl);
            if (state == UINT32_MAX || flip == UINT32_MAX) return false;
            const bool registerLocked = (state & phx::dcnzc::kOtgLockReqStatus) ==
                (lock ? phx::dcnzc::kOtgLockReqStatus : 0);
            const bool hubpLocked = bool(flip & phx::dcnzc::kFlipUpdateLocked) == lock;
            if (registerLocked && hubpLocked) return true;
            IODelay(10);
        }
        if (lock) (void)zcWrite(phx::dcnzc::kRegOtgMasterLock, 0);
        return false;
    }

    // Item #81: adapters for the pure DRR controller in phx_drr_refresh.h. The OTG master
    // update-lock callback is the same zcLockOtg() the zero-copy path already uses.
    static uint32_t drrReadThunk(void *ctx, uint32_t reg) {
        return static_cast<PhxAMDFB *>(ctx)->zcRead(reg);
    }
    static bool drrWriteThunk(void *ctx, uint32_t reg, uint32_t value) {
        return static_cast<PhxAMDFB *>(ctx)->zcWrite(reg, value);
    }
    static void drrDelayThunk(void *, uint32_t micros) { IODelay(micros); }
    static bool drrLockThunk(void *ctx, bool lock) {
        return static_cast<PhxAMDFB *>(ctx)->zcLockOtg(lock);
    }
    phx::drr::Ops drrOps() {
        return phx::drr::Ops{drrReadThunk, drrWriteThunk, drrDelayThunk, drrLockThunk, this};
    }

    bool zcFlushMmhubTlb(uint32_t vmid) {
        using namespace phx::dcnzc;
        if (vmid < kFirstVmid || vmid >= kFirstVmid + kSlotCount) return false;
        if (!fMmio || fMmio->getLength() < kMinMmioBytes) return false;
        bool gotSem = false;
        for (unsigned attempt = 0; attempt < 200; ++attempt) {
            const uint32_t sem = zcRead(kRegMmhubInvEng16Sem);
            if (sem == UINT32_MAX) return false;
            if (sem & 1u) {
                gotSem = true;
                break;
            }
            IODelay(5);
        }
        if (!gotSem) return false;
        const uint32_t mask = 1u << (vmid & 0xfu);
        bool acked = false;
        if (zcWrite(kRegMmhubInvEng16Req, mmhubInvalidateReq(vmid))) {
            for (unsigned attempt = 0; attempt < 500; ++attempt) {
                const uint32_t ack = zcRead(kRegMmhubInvEng16Ack);
                if (ack == UINT32_MAX) break;
                if (ack & mask) {
                    acked = true;
                    break;
                }
                IODelay(2);
            }
        }
        (void)zcWrite(kRegMmhubInvEng16Sem, 0u);
        if (!acked) return false;
        const uint32_t cid2 = zcRead(kRegMmhubL2ReservedCid2);
        if (cid2 == UINT32_MAX || !zcWrite(kRegMmhubL2ReservedCid2, cid2 | kMmhubL2PrivateInvBit))
            return false;
        (void)zcRead(kRegMmhubL2ReservedCid2);
        OSAddAtomic64(1, &gZcTlbFlushes);
        return true;
    }

    bool zcFlipTo(uint32_t vmid, uint64_t address, uint32_t dcnFormat) {
        if (!zcHubpPeersIdle()) return false;
        if (!phx::dcnzc::supportedDcnFormat(dcnFormat)) return false;
        const uint32_t priorFlip = zcRead(phx::dcnzc::kRegHubpFlipCtl);
        const uint32_t priorVmid = zcRead(phx::dcnzc::kRegHubpVmid0);
        const uint64_t priorProgrammed = zcAddress(phx::dcnzc::kRegHubpPrimLo, phx::dcnzc::kRegHubpPrimHi);
        const uint64_t priorEarliest = zcAddress(phx::dcnzc::kRegHubpEarliestLo, phx::dcnzc::kRegHubpEarliestHi);
        if (priorFlip == UINT32_MAX || priorVmid == UINT32_MAX || priorProgrammed == UINT64_MAX ||
            priorEarliest == UINT64_MAX ||
            (priorFlip & (phx::dcnzc::kFlipPending | phx::dcnzc::kFlipUpdateLocked)) ||
            priorProgrammed != priorEarliest || !zcLockOtg(true)) return false;
        const bool baselineCurrent = zcHubpPeersIdle() && zcApertureCurrent() &&
            phx::dcnzc::hubpGeometryReady(fWidth, fHeight, fRowBytes,
                [this](uint32_t reg) { return zcRead(reg); }, true) &&
            zcRead(phx::dcnzc::kRegHubpVmid0) == priorVmid &&
            zcAddress(phx::dcnzc::kRegHubpPrimLo, phx::dcnzc::kRegHubpPrimHi) == priorProgrammed &&
            zcAddress(phx::dcnzc::kRegHubpEarliestLo, phx::dcnzc::kRegHubpEarliestHi) == priorEarliest;
        uint32_t vmidReg = zcRead(phx::dcnzc::kRegHubpVmid0);
        const uint32_t surfCfg = zcRead(phx::dcnzc::kRegHubpSurfaceConfig);
        const uint32_t cnvcFmt = zcRead(phx::dcnzc::kRegCnvcPixelFormat);
        bool fmtOk = surfCfg != UINT32_MAX && cnvcFmt != UINT32_MAX;
        if (fmtOk && (surfCfg & phx::dcnzc::kFormatMask) != dcnFormat)
            fmtOk = zcWrite(phx::dcnzc::kRegHubpSurfaceConfig, (surfCfg & ~phx::dcnzc::kFormatMask) | dcnFormat);
        if (fmtOk && (cnvcFmt & phx::dcnzc::kFormatMask) != dcnFormat)
            fmtOk = zcWrite(phx::dcnzc::kRegCnvcPixelFormat, (cnvcFmt & ~phx::dcnzc::kFormatMask) | dcnFormat);
        bool ok = baselineCurrent && fmtOk && vmidReg != UINT32_MAX &&
            zcWrite(phx::dcnzc::kRegHubpVmid0, (vmidReg & ~0xfu) | (vmid & 0xfu)) &&
            zcWrite(phx::dcnzc::kRegHubpPrimHi, static_cast<uint32_t>(address >> 32)) &&
            zcWrite(phx::dcnzc::kRegHubpPrimLo, static_cast<uint32_t>(address));
        if (ok) curSyncInOtgLock(vmid);
        const bool unlocked = zcLockOtg(false);
        if (fmtOk) {
            // Keep the cached telemetry in step with what this flip actually programmed. Both
            // registers were composed above (a no-op when the format already matched), so the
            // cached values track the pipe even on a HOME return. The republish inside the
            // helper happens only on a real format transition, never on a steady frame stream.
            noteProgrammedSurfaceFormatLocked(
                (surfCfg & ~phx::dcnzc::kFormatMask) | dcnFormat,
                (cnvcFmt & ~phx::dcnzc::kFormatMask) | dcnFormat);
        }
        return ok && unlocked;
    }

    void curFlushSlot(uint32_t bufIdx) {
        uint8_t *base = reinterpret_cast<uint8_t *>(fCurKva) +
            static_cast<uint64_t>(bufIdx % phx::dcncur::kCursorBufferCount) * phx::dcncur::kCursorSlotBytes;
        for (uint64_t offset = 0; offset < phx::dcncur::kCursorSlotBytes; offset += 64)
            __asm__ __volatile__("clflush (%0)" :: "r"(base + offset) : "memory");
        __asm__ __volatile__("mfence" ::: "memory");
    }

    void curInitBuffer() {
        if (fCurBuf || !fMmio || fMmio->getLength() < phx::dcnzc::kMinMmioBytes) return;
        fHiDpi.setCursorPtes(nullptr, 0, 0);   // until every PTE is resident
        IOBufferMemoryDescriptor *buffer = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
            kernel_task, kIODirectionInOut | kIOMemoryPhysicallyContiguous,
            phx::dcncur::kCursorTotalBytes, phx::dcnzc::kPhysPageMask);
        if (!buffer || buffer->prepare() != kIOReturnSuccess) {
            OSSafeReleaseNULL(buffer);
            return;
        }
        uint32_t *kva = static_cast<uint32_t *>(buffer->getBytesNoCopy());
        if (!kva) {
            buffer->complete();
            buffer->release();
            return;
        }
        bool pagesOk = true;
        for (uint32_t page = 0; page < phx::dcncur::kCursorTotalPages; ++page) {
            IOByteCount segLen = 0;
            const uint64_t phys = buffer->getPhysicalSegment(
                static_cast<uint64_t>(page) * phx::dcnzc::kPageBytes, &segLen, kIOMemoryMapperNone);
            uint64_t pte = 0;
            if (segLen < phx::dcnzc::kPageBytes || !phx::dcnzc::encodeLeafPte(phys, pte)) {
                pagesOk = false;
                break;
            }
            fCurPtes[page] = pte;
        }
        if (!pagesOk) {
            bzero(fCurPtes, sizeof(fCurPtes));
            buffer->complete();
            buffer->release();
            return;
        }
        uint32_t *scratch = static_cast<uint32_t *>(IOMalloc(phx::dcncur::kCursorSlotBytes));
        if (!scratch) {
            bzero(fCurPtes, sizeof(fCurPtes));
            buffer->complete();
            buffer->release();
            return;
        }
        fCurBuf = buffer;
        fCurKva = kva;
        fCurScratch = scratch;
        bzero(fCurKva, phx::dcncur::kCursorTotalBytes);
        curFlushSlot(0);
        curFlushSlot(1);
        fCurBufReady = true;
        // Dedicated 128 KiB VRAM cursor backing inside BAR0 [0x0FC0000, 0x0FE0000), strictly
        // verified clear of every firmware/ring/TMR/VCN/scaled window.
        if (fBase && fConsoleBarBytes >= phx::dcncur::kCursorVramOffset + phx::dcncur::kCursorTotalBytes &&
            phx::hidpi::apertureClear(phx::dcncur::kCursorVramOffset, phx::dcncur::kCursorTotalBytes)) {
            if (IODeviceMemory *vm = IODeviceMemory::withRange(
                    fBase + static_cast<IOPhysicalAddress>(phx::dcncur::kCursorVramOffset),
                    static_cast<IOPhysicalLength>(phx::dcncur::kCursorTotalBytes))) {
                IOMemoryMap *vmap = vm->map(kIOMapWriteCombineCache);
                vm->release();
                if (vmap && vmap->getVirtualAddress() &&
                    vmap->getLength() >= phx::dcncur::kCursorTotalBytes) {
                    fCurVramMap = vmap;
                    fCurVramKva = reinterpret_cast<volatile uint32_t *>(vmap->getVirtualAddress());
                    const uint64_t totalDwords = phx::dcncur::kCursorTotalBytes / sizeof(uint32_t);
                    for (uint64_t i = 0; i < totalDwords; ++i) fCurVramKva[i] = 0u;
                    __asm__ __volatile__("sfence" ::: "memory");
                    fCurVramReady = true;
                } else {
                    OSSafeReleaseNULL(vmap);
                }
            }
        }
        // The scaled transaction maps these in every slot's flat table and extends the VM context
        // over the whole table, so the cursor fetch is translated through the live HUBP VMID.
        fHiDpi.setCursorPtes(fCurPtes, phx::dcncur::kCursorPageStart, phx::dcncur::kCursorTotalPages);
    }

    void curFreeBuffer() {
        fCurBufReady = false;
        fCurVramReady = false;
        fCurHasImage = false;
        fCurHwEnabled = false;
        fHiDpi.setCursorPtes(nullptr, 0, 0);
        fCurVramKva = nullptr;
        OSSafeReleaseNULL(fCurVramMap);
        if (fCurScratch) {
            IOFree(fCurScratch, phx::dcncur::kCursorSlotBytes);
            fCurScratch = nullptr;
        }
        if (fCurBuf) {
            fCurBuf->complete();
            fCurBuf->release();
            fCurBuf = nullptr;
        }
        fCurKva = nullptr;
        bzero(fCurPtes, sizeof(fCurPtes));
    }

    void curWriteDisabledInLock() {
        using namespace phx::dcncur;
        // Disable the cursor planes before anything else: the restore below removes the fetch
        // deadline the enabled cursor depends on.
        const uint32_t ctl = zcRead(kRegCursorControl);
        if (ctl != UINT32_MAX && (ctl & kCurCtlEnable))
            (void)zcWrite(kRegCursorControl, ctl & ~kCurCtlEnable);
        const uint32_t cnvc = zcRead(kRegCnvcCur0Control);
        if (cnvc != UINT32_MAX && (cnvc & kCnvcCur0Enable))
            (void)zcWrite(kRegCnvcCur0Control, cnvc & ~kCnvcCur0Enable);
        fCurHwEnabled = false;
        // Reverse-order atomic restore of the GOP/firmware deadline state. DCHUBP_CNTL goes back
        // first (HUBP_TTU_DISABLE=1), then the deadlines and watermarks, so the inherited pipe is
        // bit-for-bit what it was before the first repair. A failed write leaves fCurTtuApplied
        // set so a later disable retries instead of pretending the baseline is back.
        if (fCurTtuApplied && fCurTtuSavedValid) {
            bool restored = true;
            for (TtuReg reg : kTtuRestoreOrder)
                restored = zcWrite(ttuRegister(reg), ttuValue(fCurTtuSaved, reg)) && restored;
            if (restored) fCurTtuApplied = false;
            else OSAddAtomic64(1, &gCurErrors);
        }
    }

    // DCHUB reference clock (hubbub31_get_dchub_ref_freq): 24 MHz, or 12 MHz when the global timer
    // runs with REFDIV 2. CURSOR0_DST_OFFSET is expressed in these cycles, so the hardcoded 100 MHz
    // the first implementation passed was wrong for every mode.
    uint32_t cursorRefClkKhz() const {
        if (fMmio &&
            fMmio->getLength() >= (phx::hidpi::scanout::kRegDchubbubGlobalTimerCntl + 1) * sizeof(uint32_t)) {
            const volatile uint32_t *r = (const volatile uint32_t *)fMmio->getVirtualAddress();
            return phx::hidpi::scanout::refKhzFromTimer(r[phx::hidpi::scanout::kRegDchubbubGlobalTimerCntl]);
        }
        return 24000u;
    }

    // The cursor lives in the mode's backing coordinate space; the display engine scans the fixed
    // panel raster. In a scaled mode (e.g. 2880x1800 backing onto 2560x1600) those differ, and using
    // the raster for both hid the cursor near the right/bottom edges and skipped the DST offset ratio.
    phx::dcncur::CursorMapping cursorMapping() const {
        const phx::hidpi::ModeEntry *e = fModes.count ? &fModes.mode[fModes.current] : nullptr;
        phx::dcncur::CursorMapping m{};
        m.backingWidth = e && e->backingW ? e->backingW : fWidth;
        m.backingHeight = e && e->backingH ? e->backingH : fHeight;
        m.rasterWidth = fWidth;
        m.rasterHeight = fHeight;
        m.refClkKhz = cursorRefClkKhz();
        m.pixelClkKhz = fPanelTimingValid ? static_cast<uint32_t>(fPanelTiming.pixelClock / 1000ull) : 0u;
        return m;
    }

    // #29's scaled HiDPI session owns scanout once its transaction has latched (the native HOME
    // in zcHandOffScaledLocked clears fZcArmed). A bound, armed session whose active slot page
    // table carries the cursor BO PTEs (installed by fillPageTable for every frame) is a valid
    // cursor frame path. Suspended (display asleep) or non-scaled modes stay fail-closed.
    bool scaledCursorActive() const {
        return fHiDpiTrial && kDcnScalerPathVerified && fHiDpi.ready() &&
            fHiDpi.boundLease() != 0 && fScanout.armed() && !fHiDpi.suspended() &&
            !fDisplayAsleep && fModes.count && fModes.mode[fModes.current].scaled;
    }

    // The slot whose VA/VMID HUBP is scanning, and therefore the slot whose cursor-BO PTEs the
    // cursor fetch will be translated through. -1 means neither path currently owns scanout.
    int cursorActiveSlot() const {
        const bool frontOk = fZcFrontSlot >= 0 &&
            fZcFrontSlot < static_cast<int>(phx::dcnzc::kSlotCount);
        switch (phx::dcncur::cursorFramePath(fZcArmed, frontOk, scaledCursorActive())) {
        case phx::dcncur::CursorFramePath::kNative: return fZcFrontSlot;
        case phx::dcncur::CursorFramePath::kScaled: return static_cast<int>(fScanout.snapshot().slot);
        case phx::dcncur::CursorFramePath::kNone:
        default: return -1;
        }
    }

    phx::dcncur::CursorEligibility cursorEligibility(bool gate) const {
        phx::dcncur::CursorEligibility e{};
        e.gate = gate;
        e.bufReady = fCurBufReady;
        e.hasImage = fCurHasImage;
        e.armed = fZcArmed;
        e.frontSlotOk = fZcFrontSlot >= 0 && fZcFrontSlot < static_cast<int>(phx::dcnzc::kSlotCount);
        e.scaledActive = scaledCursorActive();
        e.powered = !fDisplayAsleep;
        e.tripped = fCurTripped;
        e.stopping = fStopping;
        return e;
    }

    // Program the cached image/position under the caller's fZcLock, taking the OTG update lock for the
    // register write window. Shared by the image/state updates and the runtime gate enable. The
    // slot follows whichever frame path owns scanout (native front slot or the scaled session's
    // live slot); no path means nothing to point the cursor at, so this is a no-op.
    bool curProgramLocked() {
        const int slot = cursorActiveSlot();
        if (slot < 0) return false;
        if (!zcLockOtg(true)) {
            OSAddAtomic64(1, &gCurErrors);
            return false;
        }
        curProgramActiveInLock(static_cast<uint32_t>(slot), fCurBufIdx);
        const bool unlocked = zcLockOtg(false);
        if (!unlocked) {
            OSAddAtomic64(1, &gCurErrors);
            curWriteDisabledInLock();
        }
        return unlocked && !fCurTripped;
    }

    // Installed in the scaled session. It runs with that session's OTG update lock held and HUBP
    // either just moved to `slot` (>= 0) or about to leave our slots (< 0). The cursor BO is not
    // mapped in the firmware VMID, so a leaving pipe must have the enable bits cleared first.
    static bool curScaledProgramThunk(void *ctx, int32_t slot) {
        PhxAMDFB *fb = static_cast<PhxAMDFB *>(ctx);
        return fb ? fb->curScaledProgramInOtgLock(slot) : false;
    }
    bool curScaledProgramInOtgLock(int32_t slot) {
        const bool gate = __atomic_load_n(&gPhxHwCursor, __ATOMIC_ACQUIRE);
        if (slot < 0 || slot >= static_cast<int32_t>(phx::dcnzc::kSlotCount) ||
            !gate || !fCurBufReady || !fCurHasImage || fCurTripped || fStopping || fDisplayAsleep) {
            curWriteDisabledInLock();   // fail-closed: never leave an address this VMID cannot map
            return false;
        }
        curProgramActiveInLock(static_cast<uint32_t>(slot), fCurBufIdx);
        return fCurHwEnabled;
    }

    // A locked snapshot of the cursor diagnostics. The flip thread (zcFlipTo ->
    // curProgramActiveInLock) and setCursorImage() both mutate the live fields under fZcLock, while
    // publishCursorDiag() runs after the lock is released because setProperty() may allocate. Pass
    // a copy so the publication can never race a writer or tear the 64-bit VA / mix a new image
    // with old register values.
    struct CursorDiagSnapshot {
        bool valid = false;
        uint32_t width = 0, height = 0, pitch = 0;
        phx::dcncur::CursorImageStats stats{};
        uint32_t slot = 0, buf = 0;
        uint64_t va = 0;
        uint32_t priorCnvc = 0, wroteCnvc = 0, wroteHubp = 0;
        uint32_t priorHubpCntl = 0, wroteHubpCntl = 0;
        uint32_t cur0Ttu0 = 0, cur0Ttu1 = 0;
        bool vramReady = false;
        bool ttuRepair = false;
    };

    // Caller must hold fZcLock.
    CursorDiagSnapshot snapshotCursorDiagLocked() const {
        CursorDiagSnapshot snap;
        snap.valid = fCurDiagValid;
        snap.width = fCurWidth;
        snap.height = fCurHeight;
        snap.pitch = fCurDiagPitch;
        snap.stats = fCurDiagStats;
        snap.slot = fCurDiagSlot;
        snap.buf = fCurDiagBuf;
        snap.va = fCurDiagVa;
        snap.priorCnvc = fCurDiagPriorCnvc;
        snap.wroteCnvc = fCurDiagWroteCnvc;
        snap.wroteHubp = fCurDiagWroteHubp;
        snap.priorHubpCntl = fCurDiagPriorHubpCntl;
        snap.wroteHubpCntl = fCurDiagWroteHubpCntl;
        snap.cur0Ttu0 = fCurDiagCur0Ttu0;
        snap.cur0Ttu1 = fCurDiagCur0Ttu1;
        snap.vramReady = fCurVramReady;
        snap.ttuRepair = fCurDiagTtuRepair;
        return snap;
    }

    // Republish the read-only cursor diagnostics from a locked snapshot. Cold paths only (a new
    // image, a gate toggle): the move hot path records the register values, but never allocates an
    // IORegistry property. Never reads the live members, so it is safe after the lock is dropped.
    void publishCursorDiag(const CursorDiagSnapshot &snap) {
        if (!snap.valid) return;
        const phx::dcncur::CursorImageStats &s = snap.stats;
        char diag[352];
        snprintf(diag, sizeof diag,
                 "w=%u h=%u pitch=%u c0=0x%08x mid=0x%08x last=0x%08x nz=%u a0=%u a255=%u "
                 "amid=%u white=%u slot=%u buf=%u va=0x%llx priorCnvc=0x%08x wroteCnvc=0x%08x "
                 "wroteHubp=0x%08x hubpCntl=0x%08x wroteHubpCntl=0x%08x "
                 "cur0Ttu=0x%08x/0x%08x ttuRepair=%u vram=%u",
                 snap.width, snap.height, snap.pitch, s.first, s.center, s.last, s.nonZero,
                 s.alphaZero, s.alphaOpaque, s.alphaPartial, s.opaqueWhite,
                 snap.slot, snap.buf, static_cast<unsigned long long>(snap.va),
                 snap.priorCnvc, snap.wroteCnvc, snap.wroteHubp,
                 snap.priorHubpCntl, snap.wroteHubpCntl, snap.cur0Ttu0, snap.cur0Ttu1,
                 snap.ttuRepair ? 1u : 0u, snap.vramReady ? 1u : 0u);
        setProperty("PhxFBHwCurDiag", diag);
    }

    void curProgramActiveInLock(uint32_t slotIndex, uint32_t bufIdx) {
        using namespace phx::dcncur;
        const PositionRegs pos = computeCursorPosition(
            fCurX, fCurY, fCurVisible, fCurWidth, fCurHeight, cursorMapping());
        const uint32_t pwr = zcRead(kRegCursorMemPwrCtrl);
        if (pwr != UINT32_MAX && (pwr & kCurMemPwrForceMask))
            (void)zcWrite(kRegCursorMemPwrCtrl, pwr & ~kCurMemPwrForceMask);
        const bool vramAddrOk = fCurVramReady && fZcHomeAddr &&
            phx::dcnzc::addressInFbAperture(fZcHomeAddr + kCursorVramOffset, kCursorTotalBytes, fZcAperture);
        const uint64_t va = cursorSurfaceAddress(slotIndex, bufIdx, fZcHomeAddr, vramAddrOk);
        const uint32_t priorCtl = zcRead(kRegCursorControl);
        const uint32_t priorCnvc = zcRead(kRegCnvcCur0Control);
        const uint32_t priorHubpCntl = zcRead(kRegHubpCntl);
        const uint32_t priorQosWm = zcRead(kRegTtuQosWm);
        const uint32_t priorSurf0Ttu0 = zcRead(kRegSurf0TtuCntl0);
        const uint32_t priorSurf0Ttu1 = zcRead(kRegSurf0TtuCntl1);
        const uint32_t priorCur0Ttu0 = zcRead(kRegCur0TtuCntl0);
        const uint32_t priorCur0Ttu1 = zcRead(kRegCur0TtuCntl1);
        if (priorCtl == UINT32_MAX || priorCnvc == UINT32_MAX || priorHubpCntl == UINT32_MAX ||
            priorQosWm == UINT32_MAX || priorSurf0Ttu0 == UINT32_MAX ||
            priorSurf0Ttu1 == UINT32_MAX || priorCur0Ttu0 == UINT32_MAX ||
            priorCur0Ttu1 == UINT32_MAX) {
            fCurTripped = true;
            phxAccelZcNoteCursorFault();
            OSAddAtomic64(1, &gCurErrors);
            curWriteDisabledInLock();
            return;
        }
        fCurDiagPriorHubpCntl = priorHubpCntl;
        // The cursor requestor's deadline setup is repaired exactly once, before the enable that
        // needs it, and only when the inherited pipe lacks it. The saved originals are the GOP
        // baseline curWriteDisabledInLock() restores on every later disable.
        if (pos.visible && !fCurTtuApplied) {
            const CursorMapping mapping = cursorMapping();
            CursorTtuInputs ttuIn{};
            ttuIn.priorHubpCntl = priorHubpCntl;
            ttuIn.priorQosWm = priorQosWm;
            ttuIn.priorSurf0Cntl0 = priorSurf0Ttu0;
            ttuIn.priorSurf0Cntl1 = priorSurf0Ttu1;
            ttuIn.priorCur0Cntl0 = priorCur0Ttu0;
            ttuIn.priorCur0Cntl1 = priorCur0Ttu1;
            ttuIn.refClkKhz = mapping.refClkKhz;
            ttuIn.pixelClkKhz = mapping.pixelClkKhz;
            ttuIn.backingWidth = mapping.backingWidth;
            ttuIn.rasterWidth = mapping.rasterWidth;
            ttuIn.htotal = fHTotal ? fHTotal : mapping.rasterWidth;
            ttuIn.cursorWidth = fCurWidth;
            const CursorTtuPlan ttu = computeCursorTtuPlan(ttuIn);
            bool ttuOk = ttu.valid;
            if (ttuOk && ttu.repairNeeded) {
                if (!fCurTtuSavedValid) {
                    fCurTtuSaved.hubpCntl = priorHubpCntl;
                    fCurTtuSaved.qosWm = priorQosWm;
                    fCurTtuSaved.surf0Cntl0 = priorSurf0Ttu0;
                    fCurTtuSaved.surf0Cntl1 = priorSurf0Ttu1;
                    fCurTtuSaved.cur0Cntl0 = priorCur0Ttu0;
                    fCurTtuSaved.cur0Cntl1 = priorCur0Ttu1;
                    fCurTtuSavedValid = true;
                }
                // Mark applied before the first write: if a later write fails, the trip path's
                // curWriteDisabledInLock() still restores whatever was already overwritten.
                fCurTtuApplied = true;
                for (TtuReg reg : kTtuRepairProgramOrder) {
                    if (reg == TtuReg::kQosWm && !ttu.writeQosWm) continue;
                    if ((reg == TtuReg::kSurf0Cntl0 || reg == TtuReg::kSurf0Cntl1) &&
                        !ttu.writeSurf0) continue;
                    if (!zcWrite(ttuRegister(reg), ttuValue(ttu.values, reg))) {
                        ttuOk = false;
                        break;
                    }
                }
            }
            fCurDiagTtuRepair = ttu.valid && ttu.repairNeeded;
            fCurDiagWroteHubpCntl =
                ttuOk && ttu.repairNeeded ? ttu.values.hubpCntl : priorHubpCntl;
            fCurDiagCur0Ttu0 = ttuOk && ttu.repairNeeded ? ttu.values.cur0Cntl0 : priorCur0Ttu0;
            fCurDiagCur0Ttu1 = ttuOk && ttu.repairNeeded ? ttu.values.cur0Cntl1 : priorCur0Ttu1;
            if (!ttuOk) {
                fCurTripped = true;
                phxAccelZcNoteCursorFault();
                OSAddAtomic64(1, &gCurErrors);
                curWriteDisabledInLock();
                return;
            }
        } else if (!pos.visible) {
            fCurDiagTtuRepair = false;
            fCurDiagWroteHubpCntl = priorHubpCntl;
            fCurDiagCur0Ttu0 = priorCur0Ttu0;
            fCurDiagCur0Ttu1 = priorCur0Ttu1;
        }
        const uint32_t wroteHubp = encodeCursorControl(
            priorCtl, pos.visible, kCursorModeDefault, fCurHwPitch, fCurLpc);
        const uint32_t wroteCnvc = encodeCnvcCursorControl(
            priorCnvc, pos.visible, kCursorModeDefault);
        // Record what this program actually composed (plain stores; published later from a cold path).
        fCurDiagPriorCnvc = priorCnvc;
        fCurDiagWroteCnvc = wroteCnvc;
        fCurDiagWroteHubp = wroteHubp;
        fCurDiagSlot = slotIndex;
        fCurDiagBuf = bufIdx % kCursorBufferCount;
        fCurDiagVa = va;
        bool ok = true;
        ok &= zcWrite(kRegCursorSurfAddrHi, static_cast<uint32_t>(va >> 32));
        ok &= zcWrite(kRegCursorSurfAddrLo, static_cast<uint32_t>(va));
        ok &= zcWrite(kRegCursorSize, encodeCursorSize(fCurWidth, fCurHeight));
        ok &= zcWrite(kRegCursorSettings, kCurSettingsChunkHdlAdjust);
        if (pos.visible) {
            ok &= zcWrite(kRegCursorPosition, pos.positionReg);
            ok &= zcWrite(kRegCursorHotSpot, pos.hotSpotReg);
            ok &= zcWrite(kRegCursorDstOffset, pos.dstOffsetReg);
        }
        ok &= zcWrite(kRegCursorControl, wroteHubp);
        ok &= zcWrite(kRegCnvcCur0Control, wroteCnvc);
        if (!ok) {
            fCurTripped = true;
            phxAccelZcNoteCursorFault();
            OSAddAtomic64(1, &gCurErrors);
            curWriteDisabledInLock();
            return;
        }
        fCurHwEnabled = pos.visible;
    }

    void curSyncInOtgLock(uint32_t vmid) {
        if (vmid >= phx::dcnzc::kFirstVmid &&
            vmid < phx::dcnzc::kFirstVmid + phx::dcnzc::kSlotCount &&
            fCurBufReady && fCurHasImage && !fCurTripped &&
            __atomic_load_n(&gPhxHwCursor, __ATOMIC_ACQUIRE)) {
            curProgramActiveInLock(vmid - phx::dcnzc::kFirstVmid, fCurBufIdx);
        } else if (fCurHwEnabled) {
            curWriteDisabledInLock();
        }
    }

    void curDisableLocked() {
        if (!fMmio || fMmio->getLength() < phx::dcnzc::kMinMmioBytes) {
            fCurHwEnabled = false;
            return;
        }
        if (!fCurHwEnabled && !fCurTtuApplied) {
            const uint32_t ctl = zcRead(phx::dcncur::kRegCursorControl);
            const uint32_t cnvc = zcRead(phx::dcncur::kRegCnvcCur0Control);
            if ((ctl == UINT32_MAX || !(ctl & phx::dcncur::kCurCtlEnable)) &&
                (cnvc == UINT32_MAX || !(cnvc & phx::dcncur::kCnvcCur0Enable)))
                return;
        }
        if (zcLockOtg(true)) {
            curWriteDisabledInLock();
            (void)zcLockOtg(false);
        } else {
            curWriteDisabledInLock();
        }
    }

    // The caller owns fZcLock and must have cleared fCurHasImage if the image is going away.
    void curDisableOwned() { curDisableLocked(); }

    // A successful mode switch changes the backing/raster the cursor was positioned for. Stop the
    // hardware cursor (keeping the cached image) so no pixel is placed with the old geometry; the
    // cached image lets the next latch or the OS's next setCursorState restore it.
    void curModeChangedLocked() {
        fCurVisible = false;   // never re-show at a stale backing coordinate
        curDisableLocked();
    }

    void curDisableImmediate() {
        if (!fZcLock) return;
        IOLockLock(fZcLock);
        fCurHasImage = false;
        curDisableLocked();
        IOLockUnlock(fZcLock);
    }

    // The caller passes the expected address/format in `sample`; every spin
    // overwrites the register fields, so on success it is exactly the sample
    // that satisfied the wait, and on failure it is the last sample seen.  A
    // HOME proof must be built from this sample, never from a later ad hoc
    // read that a delayed latch could turn into a false success.
    bool zcWaitLatched(uint32_t vmid, uint64_t address, uint32_t timeoutMs,
                       phx::dcnzc::HomeReadback *sample = nullptr) {
        uint64_t deadline = 0;
        clock_interval_to_deadline(timeoutMs, kMillisecondScale, &deadline);
        uint32_t spins = 0;
        phx::dcnzc::HomeReadback r{};
        if (sample) r = *sample;
        while (mach_absolute_time() < deadline) {
            r.flip = zcRead(phx::dcnzc::kRegHubpFlipCtl);
            r.vmid = zcRead(phx::dcnzc::kRegHubpVmid0);
            r.programmed = zcAddress(phx::dcnzc::kRegHubpPrimLo, phx::dcnzc::kRegHubpPrimHi);
            r.earliest = zcAddress(phx::dcnzc::kRegHubpEarliestLo, phx::dcnzc::kRegHubpEarliestHi);
            r.surfaceConfig = zcRead(phx::dcnzc::kRegHubpSurfaceConfig);
            if (sample) *sample = r;
            if (!phx::dcnzc::homeReadbackValid(r)) return false;
            if (phx::dcnzc::latchConfirmed(r.flip, r.vmid, r.programmed, r.earliest, vmid) &&
                r.programmed == address)
                return true;
            if (spins++ < 5) IODelay(100);
            else IOSleep(1);
        }
        return false;
    }

    bool zcWaitCurrentLatched(uint32_t timeoutMs, phx::dcnzc::HomeReadback *sample = nullptr) {
        uint64_t deadline = 0;
        clock_interval_to_deadline(timeoutMs, kMillisecondScale, &deadline);
        uint32_t spins = 0;
        phx::dcnzc::HomeReadback r{};
        if (sample) r = *sample;
        while (mach_absolute_time() < deadline) {
            r.flip = zcRead(phx::dcnzc::kRegHubpFlipCtl);
            r.vmid = zcRead(phx::dcnzc::kRegHubpVmid0);
            r.programmed = zcAddress(phx::dcnzc::kRegHubpPrimLo, phx::dcnzc::kRegHubpPrimHi);
            r.earliest = zcAddress(phx::dcnzc::kRegHubpEarliestLo, phx::dcnzc::kRegHubpEarliestHi);
            r.surfaceConfig = zcRead(phx::dcnzc::kRegHubpSurfaceConfig);
            if (sample) *sample = r;
            if (!phx::dcnzc::homeReadbackValid(r)) return false;
            // The programmed VMID is whatever the last flip selected; the predicate only needs it to be a real
            // VMID and to agree with the register's own low nibble.
            if (phx::dcnzc::latchConfirmed(r.flip, r.vmid, r.programmed, r.earliest, r.vmid & 0xfu))
                return true;
            if (spins++ < 5) IODelay(100);
            else IOSleep(1);
        }
        return false;
    }

    // ---- the Presented handoff to PhxBringup's surface fence -----------------------------------------------
    // The service is found by class name once (the same in-kernel discovery PhxAccel uses for phxGpuTelemetry).
    // Both symbols are kernel-only: a user client cannot call platform functions on the service.
    static IOService *zcBringupService() {
        static IOService *service = nullptr;
        IOService *s = __atomic_load_n(&service, __ATOMIC_ACQUIRE);
        if (s) return s;
        OSDictionary *match = IOService::serviceMatching("PhxBringup");
        if (!match) return nullptr;
        IOService *found = IOService::copyMatchingService(match);
        match->release();
        if (!found) return nullptr;
        if (!OSCompareAndSwapPtr(nullptr, found, reinterpret_cast<void *volatile *>(&service))) found->release();
        return __atomic_load_n(&service, __ATOMIC_ACQUIRE);
    }
    static IOReturn zcCallBringup(const char *fn, void *arg) {
        IOService *service = zcBringupService();
        if (!service || !fn || !arg) return kIOReturnNotFound;
        const OSSymbol *symbol = OSSymbol::withCStringNoCopy(fn);
        if (!symbol) return kIOReturnNoMemory;
        const IOReturn r = service->callPlatformFunction(symbol, false, arg, nullptr, nullptr, nullptr);
        symbol->release();
        return r;
    }

    // The version evidence is the DISPLAY TRANSACTION's, not a guess made here. nvAccelIopFlip resolved the exact
    // IOSurface the display pipe selected into (seq, backingRef) before calling us; we consume exactly that pair.
    // A transaction that carried none leaves the flip without Presented evidence (it still scans out), and a
    // version superseded between the transaction and this call is refused by the fence's newest-composited rule
    // instead of being silently recorded as another frame.
    static bool zcTransactionPresent(const PhxZeroCopyFlipRequest *request, uint32_t *backingRefOut,
                                     uint64_t *seqOut) {
        if (!request || !request->presentValid || !request->presentBackingRef || !request->presentSeq ||
            !request->surface)
            return false;
        *backingRefOut = request->presentBackingRef;
        *seqOut = request->presentSeq;
        return true;
    }

    bool zcEnsurePhysBuf() {
        if (fZcPhysPages) return fZcScaledTable != nullptr;
        IOBufferMemoryDescriptor *b = IOBufferMemoryDescriptor::inTaskWithOptions(
            kernel_task, kIODirectionInOut, phx::dcnzc::kMaxScanoutPages * sizeof(uint64_t), 4096);
        if (!b || b->prepare() != kIOReturnSuccess) {
            if (b) b->release();
            return false;
        }
        IOBufferMemoryDescriptor *s = IOBufferMemoryDescriptor::inTaskWithOptions(
            kernel_task, kIODirectionInOut, phx::dcnzc::kMaxScanoutPages * sizeof(uint64_t), 4096);
        if (!s || s->prepare() != kIOReturnSuccess) {
            if (s) s->release();
            b->complete();
            b->release();
            return false;
        }
        fZcPhysBuf = b;
        fZcPhysPages = static_cast<uint64_t *>(b->getBytesNoCopy());
        fZcScaledBuf = s;
        fZcScaledTable = static_cast<uint64_t *>(s->getBytesNoCopy());
        return fZcPhysPages != nullptr && fZcScaledTable != nullptr;
    }

    // Release a pin only when the caller has proved the pages are no longer scanned (a newer frame's confirmed
    // latch, or a confirmed HOME). A refused/unknown lease stays where it is: leaking a pin is safe, freeing pages
    // the pipe may still read is not.
    // Returns true only when the service confirmed the release. A zero lease releases nothing and returns false.
    bool zcReleasePin(uint64_t lease, uint32_t head) {
        if (!lease) return false;
        phx::dcnzc::PhxSurfDcnReleaseEsc e{};
        e.version = phx::dcnzc::kPhxSurfDcnReleaseVersion;
        e.head = head;
        e.lease = lease;
        if (zcCallBringup(phx::dcnzc::kPhxSurfDcnReleaseFn, &e) == kIOReturnSuccess && e.status == 0u) {
            OSAddAtomic64(1, &gZcLeaseReleased);
            return true;
        }
        return false;
    }

    void zcRetainOrphanPin(uint64_t lease, uint32_t head) {
        if (!lease) return;
        for (uint32_t i = 0; i < kZcOrphanLeases; i++)
            if (!fZcOrphanLease[i]) { fZcOrphanLease[i] = lease; fZcOrphanHead[i] = head; return; }
        // The ring is bounded: keeping one extra pin is the fail-safe choice.
    }

    // `request` is the explicit-disable request id (0 for an implicit HOME); `reason` is phx::dcnzc::HomeReason.
    // Called only after a confirmed HOME latch, so the recorded HOME is terminal. The front pin is the old
    // reference the classifier may attribute; orphan/scaled pins have no front observation id and are not named.
    void zcReleasePinsAfterHomeLocked(int64_t request, uint32_t reason) {
        const uint32_t frontObs = fZcFrontObs;
        if (gZcObs.enabled())
            gZcObs.home(fZcFrontLeaseHead, frontObs, (uint64_t)request, reason, true, mach_absolute_time());
        if (fZcFrontLease) {
            const bool released = zcReleasePin(fZcFrontLease, fZcFrontLeaseHead);
            if (gZcObs.enabled())
                gZcObs.release(fZcFrontLeaseHead, frontObs, 0, phx::zcobs::kViaHome, released,
                               (uint64_t)request, reason, mach_absolute_time());
        }
        fZcFrontLease = 0;
        fZcFrontLeaseHead = 0;
        fZcFrontObs = 0;
        for (uint32_t i = 0; i < kZcOrphanLeases; i++) {
            zcReleasePin(fZcOrphanLease[i], fZcOrphanHead[i]);
            fZcOrphanLease[i] = 0;
            fZcOrphanHead[i] = 0;
        }
        // A confirmed HOME also proves the pipe has left every scaled frame this framebuffer handed to #29.
        fZcScaledLeases.supersede(0, [this](uint64_t lease, uint32_t head) { zcReleasePin(lease, head); });
        zcObsPublish();
    }

    // Ask PhxBringup for the canonical registry backing of the IOSurface this transaction selected: every physical
    // page of the plane, not a copy of the descriptor's list. The display then compares each page with its own
    // descriptor; a single difference refuses the flip instead of scanning pages the fence did not vouch for.
    // `verifiedOut`, when given, is filled with the authoritative identity/layout/version/lease. The version the
    // service answers is a COMPOSITED one, and the fence only reaches Composited after the producer's exact ticket
    // was armed (scheduler result Ok) and released through Ready, so `seq` here is already a retired ticket; the
    // handoff contract is told so explicitly below.
    // `requireTicket` says whether the transaction MUST carry the exact composited version (`presentValid` plus the
    // request's own backingRef). The native path always does. The scaled path may not: the compositor re-presents a
    // frame it has already latched, and the registry answers that with no pending version (seq 0). Such a request
    // is still pinned and verified against the live entry -- `request->surface` is the exact IOSurface object, the
    // registry page list is compared with its descriptor page by page -- it just carries no Presented evidence.
    bool zcAcquireBackingLocked(const PhxZeroCopyFlipRequest *request, IOMemoryDescriptor *memory,
                                uint32_t pageCount, uint32_t *backingRefOut, uint64_t *leaseOut,
                                phx::dcnzc::VerifiedBacking *verifiedOut = nullptr, bool requireTicket = true) {
        *backingRefOut = 0;
        *leaseOut = 0;
        if (verifiedOut) *verifiedOut = phx::dcnzc::VerifiedBacking{};
        if (!request || (requireTicket && !request->presentValid) || !memory || !pageCount || !zcEnsurePhysBuf()) {
            gZcLeaseLastErr = 105;
            return false;
        }
        // The descriptor must cover the active plane span the caller will index. IOSurface pads its
        // row count to 16 (1800 -> 1808 rows), so the descriptor may be LONGER than pitch*height,
        // but never shorter: a short one would read past the last physical segment below.
        if (memory->getLength() < static_cast<uint64_t>(request->pitch) * request->height) {
            gZcLeaseLastErr = 105;
            return false;
        }
        phx::dcnzc::PhxSurfDcnAcquireEsc e{};
        e.version = phx::dcnzc::kPhxSurfDcnAcquireVersion;
        e.surfaceID = request->surfaceID;
        e.plane = request->plane;
        e.head = request->head;
        e.width = request->width;
        e.height = request->height;
        e.pitch = request->pitch;
        e.format = request->pixelFormat;   // the fourcc; the service maps it and compares with the entry
        e.maxPages = phx::dcnzc::kMaxScanoutPages;
        e.identity = request->surface;
        e.pages = fZcPhysPages;
        const IOReturn kr = zcCallBringup(phx::dcnzc::kPhxSurfDcnAcquireFn, &e);
        gZcLeaseReqPages = static_cast<SInt64>(pageCount);
        gZcLeaseAcqPages = static_cast<SInt64>(e.pageCount);
        if (kr != kIOReturnSuccess || e.status != 0u) {
            gZcLeaseLastErr = kr != kIOReturnSuccess ? 100 : static_cast<int>(e.status);
            OSAddAtomic64(1, &gZcLeaseRefused);
            return false;
        }
        // From here the service handed back a live lease. Any post-acquire rejection must give
        // that lease back: 16 unreturned leases exhaust PhxBringup's DcnLease slots and fail
        // every subsequent acquire on every surface id, permanently. The page pin is only ever
        // returned here before anything was programmed with it.
        const auto refuseLease = [&](int why) {
            gZcLeaseLastErr = why;
            OSAddAtomic64(1, &gZcLeaseRefused);
            if (e.lease) zcReleasePin(e.lease, request->head);
            return false;
        };
        if (!e.lease) return refuseLease(101);
        if (!e.backingRef) return refuseLease(102);
        // macOS IOSurface rounds the backing's row count up to 16 (1800 -> 1808 rows =
        // 20,828,160 B), so the registry's span can hold up to one padded row block more pages
        // than the active plane span (5085 vs. 5063 here). Require only that the answered span
        // COVERS the active pages and fits the scanout table: the page-by-page verification loop
        // below still pins exactly pages 0..pageCount-1, and `verified.length` stays pitch*height,
        // so checkHandoff/buildPageTable map only the 5063-page active plane.
        if (e.pageCount < pageCount || e.pageCount > phx::dcnzc::kMaxScanoutPages) return refuseLease(103);
        if (requireTicket && e.backingRef != request->presentBackingRef) return refuseLease(104);
        gZcLeaseLastErr = 0;
        for (uint32_t page = 0; page < pageCount; page++) {
            IOByteCount segmentLength = 0;
            const uint64_t mdPhys = memory->getPhysicalSegment(static_cast<uint64_t>(page) * phx::dcnzc::kPageBytes,
                                                               &segmentLength, kIOMemoryMapperNone);
            if (segmentLength < phx::dcnzc::kPageBytes || mdPhys != fZcPhysPages[page]) {
                OSAddAtomic64(1, &gZcPageMismatch);
                // Nothing has been programmed with this pin, so it is safe to give back immediately.
                zcReleasePin(e.lease, request->head);
                return false;
            }
        }
        OSAddAtomic64(1, &gZcLeaseAcquired);
        *backingRefOut = e.backingRef;
        *leaseOut = e.lease;
        if (verifiedOut) {
            verifiedOut->surfaceID = request->surfaceID;
            verifiedOut->plane = request->plane;
            verifiedOut->backingRef = e.backingRef;
            verifiedOut->pixelFormat = request->pixelFormat;
            verifiedOut->width = request->width;
            verifiedOut->height = request->height;
            verifiedOut->pitch = request->pitch;
            verifiedOut->offset = 0;
            verifiedOut->length = static_cast<uint64_t>(request->pitch) * request->height;
            verifiedOut->seq = e.seq;
            verifiedOut->lease = e.lease;
            verifiedOut->identity = request->surface;
        }
        return true;
    }

    // The scaled HiDPI desktop: the backing is NOT the panel raster, so this file must not program it as if it
    // were. With a verified scale plan and the exact generated layout, the canonical pages and the retained pin
    // are handed to the scaled transaction, which owns DSCL/DLG/OTG and the latch. Without either, the frame is
    // refused and the display takes its existing accurate path; nothing here ever CPU-scales a backing.
    IOReturn zcHandOffScaledLocked(PhxZeroCopyFlipRequest *request, IOMemoryDescriptor *memory) {
        using namespace phx::dcnzc;
        const uint32_t pageCount = spanPages(static_cast<uint64_t>(request->pitch) * request->height);
        const phx::dcnzc::ScaledHandoffFn handoff = zcScaledHandoffFn();
        const bool planVerified = handoff != nullptr;
        if (!planVerified || !pageCount || pageCount > kMaxScanoutPages ||
            !isScaledHidpiBacking(request->width, request->height, request->pitch, request->pixelFormat)) {
            OSAddAtomic64(1, &gZcScaledRefused);
            request->status = planVerified ? kGeometryMismatch : kUnsupportedFormat;
            gZcLastStatus = request->status;
            return kIOReturnUnsupported;   // the caller keeps its accurate fallback
        }
        uint32_t presentRef = 0;
        uint64_t presentSeq = 0, lease = 0;
        VerifiedBacking verified{};
        // A transaction that resolved no *pending* composited version is not a refusal. The compositor re-presents
        // an already-latched frame (and a surface with no newer Composited version answers the same way); the native
        // path has always scanned such a frame without Presented evidence, and the registry's acquire documents the
        // same contract for the scaled path. Refusing here is what turned a static 0x100 desktop into a ~50%
        // refusal stream (every other flip re-presented the frame that was already on the pipe) and drove the
        // IOAccelerator copy fallback into 0xe00002c2 on a 2880x1800 surface the 2560x1600 raster cannot copy.
        // The pin, the live-entry identity and every page are still verified below; only Presented evidence is absent.
        const bool havePresent = zcTransactionPresent(request, &presentRef, &presentSeq);
        // Scan-only is a STEADY-STATE re-present only: the scaled session is already bound and this transaction
        // names the live backing again. The first frame of a mode still needs a completed composite (it is what
        // puts the mode on the glass), so a ticket-less transaction before the session is bound stays a refusal.
        const bool steadyState = fHiDpi.boundLease() != 0 && !fHiDpi.framePending();
        if (!havePresent && !steadyState) {
            OSAddAtomic64(1, &gZcScaledNoPresent);
            OSAddAtomic64(1, &gZcScaledRefused);
            request->status = kGeometryMismatch;
            gZcLastStatus = request->status;
            return kIOReturnUnsupported;
        }
        if (!havePresent) OSAddAtomic64(1, &gZcScaledScanOnly);
        // #30 -> #29 HOME transition. The native transaction arms VMID0 scanning a slot VA
        // (fZcArmed, HUBP_VMID 1..4, VMID1..4 contexts non-zero). #29's Session::execute
        // preflight requires OTG/HUBP to be scanning the firmware surface in [fbBase, fbTop]
        // with HUBP_VMID 0 and VMID1 context 0. Take #30 HOME first, and only after a
        // transaction that names a live backing can justify it (a new composited version or
        // a repeat present); the HOME also releases every older scaled lease, which is why it
        // must run before zcAcquireBackingLocked pins the new one.
        if (fZcArmed && zcHomeLocked(true, phx::dcnzc::kHomeReasonRefusal) != kIOReturnSuccess) {
            OSAddAtomic64(1, &gZcNotReadyScaledHome);
            OSAddAtomic64(1, &gZcScaledRefused);
            request->status = kHwNotReady;
            gZcLastStatus = request->status;
            return kIOReturnUnsupported;
        }
        if (!zcAcquireBackingLocked(request, memory, pageCount, &presentRef, &lease, &verified, havePresent)) {
            OSAddAtomic64(1, &gZcScaledRefused);
            request->status = kGeometryMismatch;
            gZcLastStatus = request->status;
            return kIOReturnUnsupported;
        }
        // The registry answered a composited version; the fence reaches Composited only after the producer's
        // ticket was armed with the scheduler's own Ok, so the ticket is retired. State it, and let the contract
        // re-check every identity/span/version link before a page is read. With no pending version the acquire
        // answers seq 0, and checkHandoff admits it as scan-only: exact pages, no Presented evidence.
        const uint64_t retiredThrough = verified.seq;
        const HandoffRefusal refusal = checkHandoff(verified, retiredThrough, request->presentBackingRef,
                                                    request->presentSeq, fWidth, fHeight, fRowBytes, true);
        if (refusal != HandoffRefusal::None) {
            zcReleasePin(lease, request->head);
            OSAddAtomic64(1, &gZcScaledRefused);
            request->status = refusal == HandoffRefusal::Layout ? kGeometryMismatch : kBadArgs;
            gZcLastStatus = request->status;
            return kIOReturnUnsupported;
        }
        uint32_t written = 0;
        if (!buildPageTable(verified, fZcPhysPages, pageCount, fZcScaledTable, kMaxScanoutPages, &written)) {
            zcReleasePin(lease, request->head);
            OSAddAtomic64(1, &gZcScaledRefused);
            request->status = kBadPhysPage;
            gZcLastStatus = request->status;
            return kIOReturnUnsupported;
        }
        request->backingLease = lease;   // the out field the handoff owns: the pin travels with the report
        phx::dcnzc::lastHandoffResult = phx::dcnzc::HandoffResult::None;
        const bool accepted = handoff(&verified, fZcScaledTable, written, fWidth, fHeight, planVerified);
        const phx::dcnzc::HandoffResult result = phx::dcnzc::interpretHandoff(accepted);
        if (result != phx::dcnzc::HandoffResult::NewLatch) {
            // Only a proven "never touched the pipe" refusal may return this pin now. A transaction that wrote a
            // flip but could not confirm its latch (kTxHomeFailed/latch timeout) is Uncertain: the new pages may
            // still be scanned, so BOTH the new pin and every older one stay held until a confirmed latch/HOME.
            // Keeping a pin is a bounded leak; freeing one under a pipe that may read it corrupts the screen.
            request->backingLease = 0;   // the caller must not believe this pin was retired
            OSAddAtomic64(1, &gZcScaledRefused);
            if (result == phx::dcnzc::HandoffResult::NotTouched) {
                zcReleasePin(lease, request->head);
                OSAddAtomic64(1, &gZcScaledReleaseUntouched);
            } else {
                zcRetainOrphanPin(lease, request->head);   // drained only by a confirmed HOME
                OSAddAtomic64(1, &gZcScaledReleaseDeferred);
                request->status = kLockTimeout;
            }
            gZcLastStatus = request->status;
            return kIOReturnUnsupported;
        }
        // Accepted AND the replacement latch was confirmed. The frame's pin address is still this framebuffer's to
        // remember: record (lease -> head) so a later HOME reaches the right head, and release every older scaled
        // lease now (the newer latch proved them off the pipe). An unrecordable pin is kept, never guessed.
        if (!fZcScaledLeases.add(lease, request->head)) OSAddAtomic64(1, &gZcScaledRefused);
        fZcScaledLeases.supersede(lease, [this](uint64_t old, uint32_t head) { zcReleasePin(old, head); });
        OSAddAtomic64(1, &gZcScaledHanded);
        request->status = kOk;
        gZcLastStatus = request->status;
        return kIOReturnSuccess;
    }

    // Confirm the pending frame's OWN latch and report it. The predicate is the shared pure helper: pending and
    // update-locked clear, programmed address == EARLIEST_INUSE, programmed VMID agrees. The address must also be
    // the exact address this driver programmed -- a later flip to another slot is NOT this frame's latch.
    void zcConfirmPresentedLocked(const phx::dcnzc::HomeReadback *waited = nullptr) {
        if (!fZcPending.valid) return;
        const uint32_t flip = waited ? waited->flip : zcRead(phx::dcnzc::kRegHubpFlipCtl);
        const uint32_t vmidReg = waited ? waited->vmid : zcRead(phx::dcnzc::kRegHubpVmid0);
        const uint64_t programmed = waited ? waited->programmed : zcAddress(phx::dcnzc::kRegHubpPrimLo, phx::dcnzc::kRegHubpPrimHi);
        const uint64_t earliest = waited ? waited->earliest : zcAddress(phx::dcnzc::kRegHubpEarliestLo, phx::dcnzc::kRegHubpEarliestHi);
        if (programmed != fZcPending.address ||
            !phx::dcnzc::latchConfirmed(flip, vmidReg, programmed, earliest, fZcPending.vmid))
            return;
        IOReturn r = kIOReturnError;
        uint32_t status = 0;
        if (fZcPending.lease) {
            // v2: the pin, the version and the address/VMID read back from HEAD0 are one piece of evidence.
            phx::dcnzc::PhxSurfPresentEsc2 e{};
            e.version = phx::dcnzc::kPhxSurfPresentVersion2;
            e.surfaceID = fZcPending.surfaceID;
            e.plane = fZcPending.plane;
            e.head = fZcPending.head;
            e.backingRef = fZcPending.backingRef;
            e.seq = fZcPending.seq;
            e.latchToken = ++fZcLatchToken;   // minted only here: a VBL arrival or a submit count never reaches this
            e.identity = fZcPending.identity;
            e.lease = fZcPending.lease;
            e.address = fZcPending.address;
            e.vmid = fZcPending.vmid;
            r = zcCallBringup(phx::dcnzc::kPhxSurfPresentFn, &e);
            status = e.status;
        } else {
            phx::dcnzc::PhxSurfPresentEsc e{};
            e.version = phx::dcnzc::kPhxSurfPresentVersion;
            e.surfaceID = fZcPending.surfaceID;
            e.plane = fZcPending.plane;
            e.head = fZcPending.head;
            e.backingRef = fZcPending.backingRef;
            e.seq = fZcPending.seq;
            e.latchToken = ++fZcLatchToken;
            e.identity = fZcPending.identity;
            r = zcCallBringup(phx::dcnzc::kPhxSurfPresentFn, &e);
            status = e.status;
        }
        const bool accepted = r == kIOReturnSuccess && status == 0u;
        if (accepted) OSAddAtomic64(1, &gZcPresented);
        else OSAddAtomic64(1, &gZcPresentRefused);
        // The new frame is now the one on the pipe (its latch was confirmed), whether or not the fence accepted the
        // report: only now may the frame it replaced give its pin back. The old pin is returned only when the
        // successor is a DIFFERENT frame (different lease); a re-present of the same pin has nothing to return.
        const uint32_t newObs = gZcObs.mintObs();
        const uint32_t oldObs = fZcFrontObs;
        const bool different = fZcFrontLease != 0 && fZcFrontLease != fZcPending.lease;
        if (gZcObs.enabled()) gZcObs.replace(fZcPending.head, oldObs, newObs, mach_absolute_time());
        if (different) {
            const bool released = zcReleasePin(fZcFrontLease, fZcFrontLeaseHead);
            if (gZcObs.enabled())
                gZcObs.release(fZcFrontLeaseHead, oldObs, newObs, phx::zcobs::kViaReplace, released,
                               0, 0, mach_absolute_time());
        }
        fZcFrontLease = fZcPending.lease;
        fZcFrontLeaseHead = fZcPending.head;
        fZcFrontObs = newObs;
        fZcPending.valid = false;
        zcObsPublish();
    }

    // The frame is being displaced (HOME, recycle, disable, fault) without a confirmed latch. Its evidence is
    // dropped, never reported; the slot's own references are released by the caller only after the usual
    // zcWaitCurrentLatched / HOME safety checks.
    void zcDropPendingLocked() {
        if (!fZcPending.valid) return;
        // The frame was displaced without a confirmed latch. Its pin is NOT returned here: a later confirmed HOME
        // is what proves the pipe stopped reading it.
        zcRetainOrphanPin(fZcPending.lease, fZcPending.head);
        fZcPending.valid = false;
        OSAddAtomic64(1, &gZcPresentUnconfirmed);
    }

    void zcFlushTable(ZcSlot &slot) {
        const uint64_t bytes = phx::dcnzc::kPageTableBytes;
        for (uint64_t offset = 0; offset < bytes; offset += 64)
            __asm__ __volatile__("clflush (%0)" :: "r"(reinterpret_cast<uint8_t *>(slot.pageTableKva) + offset) : "memory");
        __asm__ __volatile__("mfence" ::: "memory");
    }

    bool zcEnsurePageTable(ZcSlot &slot) {
        if (slot.pageTable && slot.pageTableKva && slot.pageTablePhys) return true;
        IOBufferMemoryDescriptor *buffer = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
            kernel_task, kIODirectionInOut | kIOMemoryPhysicallyContiguous, phx::dcnzc::kPageTableBytes,
            phx::dcnzc::kPhysPageMask);
        if (!buffer || buffer->prepare() != kIOReturnSuccess) {
            OSSafeReleaseNULL(buffer);
            return false;
        }
        const uint64_t phys = buffer->getPhysicalSegment(0, nullptr, kIOMemoryMapperNone);
        if (!phx::dcnzc::validPhysPage(phys) || !buffer->getBytesNoCopy()) {
            buffer->complete();
            buffer->release();
            return false;
        }
        slot.pageTable = buffer;
        slot.pageTableKva = static_cast<uint64_t *>(buffer->getBytesNoCopy());
        slot.pageTablePhys = phys;
        bzero(slot.pageTableKva, phx::dcnzc::kPageTableBytes);
        zcFlushTable(slot);
        return true;
    }

    bool zcContextFields(uint32_t vmid, uint32_t fields[phx::dcnzc::kContextFieldCount]) const {
        const uint32_t base = phx::dcnzc::vmCtxBase(vmid);
        for (uint32_t field = 0; field < phx::dcnzc::kContextFieldCount; ++field) {
            fields[field] = zcRead(base + field);
            if (fields[field] == UINT32_MAX) return false;
        }
        return true;
    }

    bool zcClearContext(uint32_t vmid, ZcSlot &slot) {
        if (!slot.contextOwned) return true;
        uint32_t current[phx::dcnzc::kContextFieldCount]{};
        if (!zcContextFields(vmid, current) ||
            !phx::dcnzc::contextMatchesOwnedState(slot.expectedContext, current)) {
            slot.active = false;
            slot.contextReady = false;
            return false;
        }
        const uint32_t base = phx::dcnzc::vmCtxBase(vmid);
        bool writesOk = true;
        writesOk &= zcWrite(base + 3, 0);
        writesOk &= zcWrite(base + 4, 0);
        writesOk &= zcWrite(base + 5, 0);
        writesOk &= zcWrite(base + 6, 0);
        writesOk &= zcWrite(base + 0, 0);
        writesOk &= zcWrite(base + 1, 0);
        writesOk &= zcWrite(base + 2, 0);
        if (!writesOk || !zcContextFields(vmid, current) ||
            !phx::dcnzc::contextFieldsClear(current)) {
            slot.active = false;
            slot.contextReady = false;
            return false;
        }
        if (!zcFlushMmhubTlb(vmid)) {
            slot.active = false;
            slot.contextReady = false;
            return false;
        }
        slot.contextOwned = false;
        slot.contextReady = false;
        return true;
    }

    bool zcProgramContext(uint32_t vmid, uint64_t vaBase, uint32_t pageCount, uint64_t ptPhys, ZcSlot &slot) {
        uint64_t root = 0;
        if (!phx::dcnzc::encodeRootEntry(ptPhys, root) || !pageCount || pageCount > phx::dcnzc::kMaxPages) return false;
        const uint64_t firstPage = vaBase / phx::dcnzc::kPageBytes;
        const uint64_t lastPage = firstPage + pageCount - 1;
        const uint32_t base = phx::dcnzc::vmCtxBase(vmid);
        slot.expectedContext[0] = 0;
        slot.expectedContext[1] = static_cast<uint32_t>(root >> 32);
        slot.expectedContext[2] = static_cast<uint32_t>(root);
        slot.expectedContext[3] = static_cast<uint32_t>(firstPage >> 32);
        slot.expectedContext[4] = static_cast<uint32_t>(firstPage);
        slot.expectedContext[5] = static_cast<uint32_t>(lastPage >> 32);
        slot.expectedContext[6] = static_cast<uint32_t>(lastPage);
        uint32_t current[phx::dcnzc::kContextFieldCount]{};
        if (!zcContextFields(vmid, current) || !phx::dcnzc::contextFieldsClear(current)) return false;
        (void)zcRecordVmidUsed(vmid);
        slot.contextOwned = true;
        if (!zcWrite(base + 3, static_cast<uint32_t>(firstPage >> 32)) ||
            !zcWrite(base + 4, slot.expectedContext[4]) ||
            !zcWrite(base + 5, slot.expectedContext[5]) ||
            !zcWrite(base + 6, slot.expectedContext[6]) ||
            !zcWrite(base + 0, 0) ||
            !zcWrite(base + 1, slot.expectedContext[1])) return false;
        if (!zcContextFields(vmid, current) ||
            !phx::dcnzc::contextMatchesOwnedState(slot.expectedContext, current) || current[2] != 0 ||
            !zcWrite(base + 2, slot.expectedContext[2])) return false;
        for (unsigned attempt = 0; attempt < 1000; ++attempt) {
            const uint32_t ready = zcRead(base + 2);
            if (ready == UINT32_MAX) return false;
            if (ready == slot.expectedContext[2])
                return zcContextFields(vmid, current) &&
                    phx::dcnzc::contextMatchesExactState(slot.expectedContext, current) &&
                    zcFlushMmhubTlb(vmid);
            IODelay(10);
        }
        return false;
    }

    bool zcRestoreAperture() {
        return zcWrite(phx::dcnzc::kRegHubpL1TlbCntl, fZcOrigL1Tlb) &&
            zcWrite(phx::dcnzc::kRegHubpSysAperLow, fZcOrigSysLow) &&
            zcWrite(phx::dcnzc::kRegHubpSysAperHigh, fZcOrigSysHigh) &&
            zcRead(phx::dcnzc::kRegHubpL1TlbCntl) == fZcOrigL1Tlb &&
            zcRead(phx::dcnzc::kRegHubpSysAperLow) == fZcOrigSysLow &&
            zcRead(phx::dcnzc::kRegHubpSysAperHigh) == fZcOrigSysHigh;
    }

    bool zcRecordVmidUsed(uint32_t vmid) {
        if (vmid < phx::dcnzc::kFirstVmid || vmid >= phx::dcnzc::kFirstVmid + phx::dcnzc::kSlotCount)
            return false;
        const uint32_t slotIndex = vmid - phx::dcnzc::kFirstVmid;
        const uint32_t consumed = fZcVmidsConsumed | (1u << slotIndex);
        if (consumed != fZcVmidsConsumed && fPCI)
            (void)fPCI->setProperty("PhxDcnZeroCopyVmidsConsumed", consumed, 32);
        fZcVmidsConsumed = consumed;
        return true;
    }

    void zcReleaseSurface(ZcSlot &slot) {
        if (slot.memory) {
            if (slot.prepared) slot.memory->complete(kIODirectionOut);
            slot.memory->release();
        }
        if (slot.surface) slot.surface->release();
        slot.memory = nullptr;
        slot.surface = nullptr;
        slot.surfaceID = 0;
        slot.pixelFormat = 0;
        slot.lastUseSeq = 0;
        slot.prepared = false;
        slot.active = false;
        slot.contextReady = false;
        slot.contextOwned = false;
        bzero(slot.expectedContext, sizeof(slot.expectedContext));
    }

    // Publish one accepted observation and its explicit-request result to the
    // detached opaque payload.  Called only under fZcLock.
    void publishHomeLocked(const phx::dcnzc::HomeInputs &in, int64_t explicitRequest) {
        if (!fZcHomeCoordinator.publish(in, explicitRequest)) return;
        zcPublishHomeRequest(fZcHomeCoordinator.request());
    }

    // `explicitRequest` is nonzero only for the write that is closing the
    // gate.  Every other caller (sleep, fault, refusal, platform, stop) passes
    // 0, so its HOME can advance the general attempt epoch but can never
    // overwrite the disable request's proof.
    IOReturn zcHomeLocked(bool teardownAll, uint32_t reason = phx::dcnzc::kHomeReasonRefusal,
                          int64_t explicitRequest = 0) {
        const bool armedOnEntry = fZcArmed;
        const bool gateOff = __atomic_load_n(&gPhxZeroCopy, __ATOMIC_ACQUIRE) == 0;
        const int64_t epoch = fZcHomeCoordinator.beginAttempt(reason).epoch;
        // Only an explicit repeat may re-verify the retained HOME; an
        // unrelated unarmed attempt keeps expectedAddress 0 and is reported as
        // unarmed/shared-only, never as a latch.
        const bool retained = explicitRequest != 0 && !armedOnEntry && fZcRetainedHomeAddr != 0;
        const uint64_t expectedAddress =
            armedOnEntry ? fZcHomeAddr : (retained ? fZcRetainedHomeAddr : 0);
        const uint32_t expectedFormat =
            armedOnEntry ? (fZcOrigSurfCfg & phx::dcnzc::kFormatMask)
                         : (retained ? fZcRetainedHomeFmt : 0u);

        phx::dcnzc::HomeReadback sample{};
        sample.expectedAddress = expectedAddress;
        sample.expectedFormat = expectedFormat;
        const auto readNow = [&]() {
            phx::dcnzc::HomeReadback r = sample;   // keep the expected fields
            r.flip = zcRead(phx::dcnzc::kRegHubpFlipCtl);
            r.vmid = zcRead(phx::dcnzc::kRegHubpVmid0);
            r.programmed = zcAddress(phx::dcnzc::kRegHubpPrimLo, phx::dcnzc::kRegHubpPrimHi);
            r.earliest = zcAddress(phx::dcnzc::kRegHubpEarliestLo, phx::dcnzc::kRegHubpEarliestHi);
            r.surfaceConfig = zcRead(phx::dcnzc::kRegHubpSurfaceConfig);
            return r;
        };
        const auto publish = [&](const phx::dcnzc::HomeReadback &r, bool flipIssued, bool pinsReleased,
                                 bool contextsCleared, bool apertureRestored, bool teardownAlready) {
            phx::dcnzc::HomeInputs in{};
            in.epoch = epoch;
            in.reason = reason;
            in.armedOnEntry = armedOnEntry;
            in.teardownRequested = teardownAll;
            in.flipIssued = flipIssued;
            in.pinsReleased = pinsReleased;
            in.gateOff = gateOff;
            in.readback = r;
            in.contextsCleared = contextsCleared;
            in.apertureRestored = apertureRestored;
            in.teardownAlreadyComplete = teardownAlready;
            publishHomeLocked(in, explicitRequest);
        };

        // Unarmed: a previous presentation, sleep HOME or completed disable can
        // never answer a new attempt.  A repeated explicit disable may verify
        // the retained HOME address with a fresh sample (the teardown already
        // completed in this gate-off generation); everything else is reported
        // as unarmed/invalid, never terminal.
        if (!armedOnEntry) {
            if (retained) {
                if (!zcWaitLatched(0, fZcRetainedHomeAddr, 50, &sample)) {
                    publish(sample, false, false, false, false, false);
                    return kIOReturnBusy;
                }
                publish(sample, false, false, true, true, true);
                return kIOReturnSuccess;
            }
            publish(readNow(), false, false, false, false, false);
            return kIOReturnSuccess;
        }
        // Keep pending evidence through the current latch wait. Its successful readback may be
        // the first proof that the pending frame reached the pipe.
        zcConfirmPresentedLocked();
        curDisableLocked();
        const uint32_t fault = zcRead(phx::dcnzc::kRegVmFaultStatus);
        if ((fault == UINT32_MAX || (fault & 0xffffu) != 0) && !fZcTripped) {
            fZcTripped = true;
            OSAddAtomic64(1, &gZcFaults);
        }
        sample = readNow();
        if (!phx::dcnzc::homeReadbackValid(sample)) {
            publish(sample, false, false, false, false, false);
            return kIOReturnNotReady;
        }
        const uint32_t homeFmt = fZcOrigSurfCfg & phx::dcnzc::kFormatMask;
        const uint32_t liveFmt = sample.surfaceConfig & phx::dcnzc::kFormatMask;
        bool flipIssued = false;
        if ((sample.vmid & 0xfu) != 0 || sample.programmed != fZcHomeAddr || liveFmt != homeFmt) {
            if (!zcWaitCurrentLatched(50, &sample)) {
                publish(sample, false, false, false, false, false);
                return kIOReturnBusy;
            }
            if (fZcPending.valid) {
                zcConfirmPresentedLocked(&sample);
                if (!fZcPending.valid) OSAddAtomic64(1, &gZcHomePendingConfirmed);
            }
            if (!zcFlipTo(0, fZcHomeAddr, homeFmt)) {
                publish(sample, false, false, false, false, false);
                return kIOReturnBusy;
            }
            flipIssued = true;
            if (!zcWaitLatched(0, fZcHomeAddr, 50, &sample)) {
                publish(sample, flipIssued, false, false, false, false);
                return kIOReturnBusy;
            }
        } else if (!zcWaitLatched(0, fZcHomeAddr, 50, &sample)) {
            publish(sample, false, false, false, false, false);
            return kIOReturnBusy;
        }
        // `sample` is exactly the spin that satisfied the HOME wait.  Publish
        // that observation even if teardown later fails: a teardown failure
        // must not erase the latch proof, and no later ad hoc read can turn a
        // failed wait into a success.
        const phx::dcnzc::HomeReadback confirmed = sample;
        if (fZcPending.valid) {
            OSAddAtomic64(1, &gZcHomePendingUnconfirmed);
            zcDropPendingLocked();
        }
        fZcFrontSlot = -1;
        // HOME is latched: no slot frame is on the pipe any more, so every pin of ours can go. This is also what
        // the orphan list waited for; before this point a dropped frame's pages are never freed.
        zcReleasePinsAfterHomeLocked(explicitRequest, reason);
        if (!teardownAll) {
            publish(confirmed, flipIssued, true, false, false, false);
            return kIOReturnSuccess;
        }
        bool contextsCleared = true;
        for (uint32_t index = 0; index < phx::dcnzc::kSlotCount; ++index) {
            ZcSlot &slot = fZcSlots[index];
            if (slot.contextOwned && !zcClearContext(phx::dcnzc::kFirstVmid + index, slot)) {
                contextsCleared = false;
                continue;
            }
            zcReleaseSurface(slot);
        }
        if (!contextsCleared) {
            publish(confirmed, flipIssued, true, false, false, false);
            return kIOReturnNotReady;
        }
        if (!zcRestoreAperture()) {
            publish(confirmed, flipIssued, true, true, false, false);
            return kIOReturnNotReady;
        }
        fZcArmed = false;
        fZcHomeAddr = 0;
        // Retaining the HOME address is what lets a repeated explicit disable
        // re-read the latch instead of borrowing stale evidence.  Only the
        // explicit request may create that retained proof: a sleep, fault,
        // refusal or stop HOME must not answer a later disable request.  It is
        // cleared by every re-enable/reset/power transition.
        if (explicitRequest != 0) {
            fZcRetainedHomeAddr = expectedAddress;
            fZcRetainedHomeFmt = expectedFormat;
        }
        publish(confirmed, flipIssued, true, true, true, false);
        return kIOReturnSuccess;
    }

    IOReturn zcHome(bool teardownAll, uint32_t reason = phx::dcnzc::kHomeReasonRefusal,
                    int64_t explicitRequest = 0) {
        if (!fZcLock) return kIOReturnNotReady;
        IOLockLock(fZcLock);
        IOReturn result = zcHomeLocked(teardownAll, reason, explicitRequest);
        IOLockUnlock(fZcLock);
        return result;
    }

    // The one release channel used by #30's global thunk and #29's HOME hook. It names a
    // lease, never a head; the ring records which head that lease was pinned for. A lease the
    // ring does not hold was already retired, so this is a no-op rather than a second release.
    void zcReleaseScaledLease(uint64_t lease) {
        if (!lease || !fZcLock) return;
        // The global thunk is reachable from inside handoff(), where fZcLock is already held and
        // IOLockLock is not recursive. A failed try-lock therefore leaves the lease in the ring
        // (a later confirmed HOME releases it) instead of deadlocking or releasing under a pipe we
        // cannot prove has moved on. Callers already inside the domain use the explicit owned entry.
        if (!IOLockTryLock(fZcLock)) { OSAddAtomic64(1, &gZcScaledReleaseDeferred); return; }
        zcReleaseScaledLeaseLocked(lease);
        IOLockUnlock(fZcLock);
    }
    void zcReleaseScaledLeaseLocked(uint64_t lease) {
        uint32_t head = 0;
        if (fZcScaledLeases.take(lease, &head)) zcReleasePin(lease, head);
    }
public:
    static uint64_t hiDpiClock(void *) { uint64_t ns=0; absolutetime_to_nanoseconds(mach_absolute_time(), &ns); return ns; }
    bool hiDpiTableInit() {
        if (fHiDpiTable) return true;
        if (!kDcnScalerPathVerified && !fHiDpiTrial) return false;
        const size_t bytes = phx::hidpi::scanout::kSlotCount * phx::hidpi::scanout::kPageTableBytes;
        IOBufferMemoryDescriptor *b = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
            kIODirectionInOut | kIOMemoryPhysicallyContiguous, bytes, phx::hidpi::scanout::kPhysPageMask);
        if (!b || b->prepare() != kIOReturnSuccess) { OSSafeReleaseNULL(b); return false; }
        phx::hidpi::present::TableSetBuffer t;
        t.tables = static_cast<uint64_t *>(b->getBytesNoCopy());
        t.phys = b->getPhysicalSegment(0, nullptr, kIOMemoryMapperNone);
        t.capacity = phx::hidpi::scanout::kMaxPages;
        if (!t.tables || !phx::hidpi::scanout::validPhysPage(t.phys) ||
            t.phys > phx::hidpi::scanout::kAddressLimit - bytes) { b->complete(); OSSafeReleaseNULL(b); return false; }
        bzero(t.tables, bytes);
        // The DCN/MMHUB walks this root through its own cache: write back every line and fence
        // before any context can point at it, exactly as zcFlushTable does for #42's table.
        for (size_t offset = 0; offset < bytes; offset += 64)
            __asm__ __volatile__("clflush (%0)" ::
                                 "r"(reinterpret_cast<uint8_t *>(t.tables) + offset) : "memory");
        __asm__ __volatile__("mfence" ::: "memory");
        fHiDpiTable = b;
        fHiDpi.setTableSet(t);
        return true;
    }
    void hiDpiTableFree() {
        if (!fHiDpiTable) return;
        fHiDpiTable->complete(); OSSafeReleaseNULL(fHiDpiTable);
        fHiDpi.setTableSet(phx::hidpi::present::TableSetBuffer{});
    }
    static void hiDpiResult(phx::dcnzc::HandoffResult) { /* Adapter::handoff writes lastHandoffResult */ }
    static void hiDpiRelease(void *ctx, uint64_t lease) {
        PhxAMDFB *fb = static_cast<PhxAMDFB *>(ctx);
        // Adapter::end() runs inside the producer's locked domain: release the confirmed
        // pin through the explicit locked entry, never re-lock IOLock.
        if (fb) fb->zcReleaseScaledLeaseLocked(lease);
    }
    // DPPCLK readback from the DCCG block. Session::execute refuses a scaled transaction unless
    // the pipe's DPP clock is verified at the plan's rate; this is the only writer of
    // fScanout.setDppClock. Read-only unless the live DTO divides the global DPPCLK below the
    // plan while the global is already high enough, in which case only DPPCLK0_DTO_PARAM.PHASE
    // is raised (never the SMU mailbox).
    bool syncHardwareDppClock(bool allowDtoBump) {
        if (!fMmio) return false;
        const uint64_t last = static_cast<uint64_t>(phx::hidpi::scanout::kRegDppClkDtoCtrl) + 1u;
        if (fMmio->getLength() < last * 4u) return false;
        phx::hidpi::MmioOps ops{ dcnMmioRead, dcnMmioWrite, fMmio };
        uint32_t planDppKhz = 0;
        const uint32_t refKhz = fScanout.panel().refKhz;
        if (!phx::hidpi::panelDmlGet(
                phx::hidpi::scanout::panelPlan(phx::hidpi::scanout::kPlanScaled, refKhz),
                "clk.dppclk_khz", &planDppKhz))
            planDppKhz = 0;
        const phx::hidpi::scanout::DccgReadback c =
            phx::hidpi::scanout::readDccgClock(ops, planDppKhz, allowDtoBump);
        fScanout.setDppClock(c.dppClock());
        setProperty("PhxFBHwDispClkKhz", (unsigned long long)c.dispKhz, 32);
        setProperty("PhxFBHwDppClkKhz", (unsigned long long)c.pipeDppKhz, 32);
        setProperty("PhxFBDentistRaw", (unsigned long long)c.dentistRaw, 32);
        setProperty("PhxFBDtoCtrlRaw", (unsigned long long)c.dtoCtrlRaw, 32);
        setProperty("PhxFBDtoParamRaw", (unsigned long long)c.dtoParamRaw, 32);
        return c.verified;
    }
    // Publish a real transaction failure (never NoFrame/Off; those are the ordinary
    // retry-until-the-producer-catches-up states) so the one failure survives the retry that
    // would overwrite Last*. Shared by the frame handoff AND the scaled-session teardown, so
    // "restore to the firmware surface failed" is as diagnosable as an admission failure: the
    // exact stage, the rollback sub-step, and the register/expected/got words.
    void publishHiDpiFailure(const phx::hidpi::present::Outcome &o, const char *where) {
        const int stage = (int)(o.tx.failedStage != phx::hidpi::scanout::kStageNone
                                    ? o.tx.failedStage : o.tx.stage);
        gZcScaledFailAdm = (int)o.admission;
        gZcScaledFailTx = (int)o.tx.status;
        gZcScaledFailStage = stage;
        gZcScaledFailDetail = o.tx.failDetail;
        setProperty("PhxFBHiDpiFailAdm", (unsigned long long)gZcScaledFailAdm, 32);
        setProperty("PhxFBHiDpiFailTx", (unsigned long long)gZcScaledFailTx, 32);
        setProperty("PhxFBHiDpiFailStage", (unsigned long long)gZcScaledFailStage, 32);
        setProperty("PhxFBHiDpiFailDetail", (unsigned long long)gZcScaledFailDetail, 32);
        setProperty("PhxFBHiDpiFailReg", (unsigned long long)o.tx.failReg, 32);
        setProperty("PhxFBHiDpiFailExpected", (unsigned long long)o.tx.failExpected, 32);
        setProperty("PhxFBHiDpiFailGot", (unsigned long long)o.tx.failGot, 32);
        if (gZcScaledFailLogged < 8) {
            ++gZcScaledFailLogged;
            PFBLOG("%s fail #%d: adm=%d back=%d tx=%d stage=%d failedStage=%d detail=0x%x "
                   "reg=0x%x expected=0x%x got=0x%x started=%d latched=%d home=%d rolled=%d "
                   "ctx=%d regs=%d",
                   where, gZcScaledFailLogged, (int)o.admission, (int)o.backingRefusal,
                   (int)o.tx.status, (int)o.tx.stage, (int)o.tx.failedStage,
                   o.tx.failDetail, o.tx.failReg, o.tx.failExpected, o.tx.failGot,
                   (int)o.tx.started, (int)o.tx.surfaceLatched, (int)o.tx.homeConfirmed,
                   (int)o.tx.rolledBack, (int)o.tx.contextReleased, (int)o.tx.registersRestored);
            // A latch timeout used to report one opaque word (0x110000). Decode each tested
            // field so the next one names exactly which word disagreed and whether the
            // high address word carried the non-address [31:16] status bits.
            if (o.tx.failedStage == phx::hidpi::scanout::kStageLatch) {
                const uint32_t d = o.tx.failDetail;
                PFBLOG("hidpi latch detail: flip=0x%x vmid=%u primLoOk=%d primHiOk=%d "
                       "earLoOk=%d earHiOk=%d primHiUpper=%d earHiUpper=%d readFailed=%d",
                       d & 0xffffu, (d >> 16) & 0xfu,
                       (d & phx::hidpi::scanout::kLatchPrimLoMatch) ? 1 : 0,
                       (d & phx::hidpi::scanout::kLatchPrimHiMatch) ? 1 : 0,
                       (d & phx::hidpi::scanout::kLatchEarLoMatch) ? 1 : 0,
                       (d & phx::hidpi::scanout::kLatchEarHiMatch) ? 1 : 0,
                       (d & phx::hidpi::scanout::kLatchPrimHiUpper) ? 1 : 0,
                       (d & phx::hidpi::scanout::kLatchEarHiUpper) ? 1 : 0,
                       (d & phx::hidpi::scanout::kLatchReadFailed) ? 1 : 0);
            }
        }
    }
    bool hiDpiHandoff(const phx::dcnzc::VerifiedBacking *backing, const uint64_t *pageTable,
                      uint32_t pageCount, uint32_t rasterW, uint32_t rasterH, bool planVerified) {
        // The transaction's DPPCLK gate reads what this file last measured. Refresh it at the
        // moment a frame is about to be admitted (first frame after a mode publish or wake).
        if (fHiDpi.framePending() || fHiDpi.resumed()) (void)syncHardwareDppClock(true);
        const bool ok = fHiDpi.handoff(backing, pageTable, pageCount, rasterW, rasterH, planVerified);
        // The scaled transaction programmed HUBP/CNVC through the #29 scanout session (this
        // file holds fZcLock here). Mirror the live format into the cached telemetry; the
        // helper republishes only on an actual transition, so this costs two MMIO reads on the
        // handoff and nothing on a steady scaled frame stream.
        if (ok) {
            const uint32_t surf = zcRead(phx::dcnzc::kRegHubpSurfaceConfig);
            const uint32_t cnvc = zcRead(phx::dcnzc::kRegCnvcPixelFormat);
            if (surf != UINT32_MAX && cnvc != UINT32_MAX)
                noteProgrammedSurfaceFormatLocked(surf, cnvc);
        }
        const auto &o = fHiDpi.last();
        // A successful admission is where fResumePending clears (the pipe has re-accepted the
        // mode), so the published property must follow it back to false; otherwise a live
        // "Yes" survives the whole session (the P0 Step 4 R3 residual).
        publishHiDpiResume();
        gZcScaledLastAdm = (int)o.admission;
        gZcScaledLastTx = (int)o.tx.status;
        // Only a real transaction failure is a first failure. kAdmissionNoFrame is the ordinary
        // retry-until-the-producer-catches-up admission and kAdmissionOff is the trial being off;
        // letting either overwrite the Fail* variables would hide the one frame that refused.
        if (!ok && o.admission != phx::hidpi::present::kAdmissionNoFrame &&
            o.admission != phx::hidpi::present::kAdmissionOff)
            publishHiDpiFailure(o, "hidpi handoff");
        setProperty("PhxFBHiDpiLastAdmission", (unsigned long long)(int)o.admission, 32);
        setProperty("PhxFBHiDpiFramesLatched", (unsigned long long)(o.admission == phx::hidpi::present::kAdmissionOk), 32);
        setProperty("PhxFBHiDpiLeasesHeld", (unsigned long long)fHiDpi.leasesHeld(), 32);
        return ok;
    }
    // Publish the live resume-pending state. Cached so a steady frame stream costs one compare,
    // never an IORegistry write; a value change (wake arms it, the first admitted frame or end()
    // clears it) is written exactly once.
    void publishHiDpiResume() {
        const bool pending = fHiDpi.resumed();
        if (pending == fHiDpiResumePub) return;
        fHiDpiResumePub = pending;
        setProperty("PhxFBHiDpiResumePending", pending ? kOSBooleanTrue : kOSBooleanFalse);
    }
    // Display power. A display-engine reset clears the VM context this kext programmed, so
    // the next completed frame after wake must be re-admitted. No pin is returned on the
    // power transition itself; the new latch is the only proof that it is safe.
    void hiDpiPower(bool on) {
        // A display-engine reset loses the DPP DTO and may re-clock the block: measure again on
        // wake before the next frame's admission consults the DPPCLK gate.
        if (on) (void)syncHardwareDppClock(true);
        if (!fHiDpi.wired()) return;
        if (on) {
            const bool wasSuspended = fHiDpi.suspended();
            fHiDpi.resume();
            // The observed compositor wake settled in 0.5 s. Repeated power-on
            // notifications must not extend the 750 ms window.
            if (wasSuspended && fHiDpi.resumed())
                clock_interval_to_deadline(750, kMillisecondScale, &fHiDpiWakeDeadline);
            publishHiDpiResume();
        } else {
            fHiDpiWakeDeadline = 0;
            fHiDpi.suspend();
        }
    }
    // Called with fZcLock held (the shared domain). Closes admission and retires HOME while
    // the same domain excludes a producer already inside zcHandOffScaledLocked.
    void hiDpiQuiesceLocked() {
        // Undo the gate that was set in start(), so a later sysctl disable cannot call back
        // into an instance whose shared domain is already being torn down.
        if (phx::dcnzc::scaledRelease == &zcScaledReleaseThunk) phx::dcnzc::scaledRelease = nullptr;
        if (phx::dcnzc::scaledHandoff == phxHiDpiHandoff) phx::dcnzc::scaledHandoff = nullptr;
        if (phx::dcnzc::scaledResult == &PhxAMDFB::hiDpiResult) phx::dcnzc::scaledResult = nullptr;
        if (gHiDpiFb == this) gHiDpiFb = nullptr;
        fScanout.setCursorProgram(nullptr, nullptr);
        // The instance is going away: close the trial explicitly. end() no longer does it (a
        // clean native return must keep the operator's opt-in armed for the next scaled switch).
        fHiDpi.endTrial();
        fHiDpi.setRelease(nullptr, nullptr);
        if (fHiDpi.boundLease() || fScanout.armed()) {
            fHiDpi.setRelease(&PhxAMDFB::hiDpiRelease, this);
            const auto o = fHiDpi.end();
            if (!o.modePublishable || fScanout.armed()) {
                setProperty("PhxFBHiDpiQuiesceSafe", kOSBooleanFalse);
                return;   // keep roots and #30's pin: HOME unproven
            }
        }
        setProperty("PhxFBHiDpiQuiesceSafe", kOSBooleanTrue);
        hiDpiTableFree();
    }
    // Installed as phx::dcnzc::scaledRelease. A plain function pointer carries no instance, so the process-wide
    // framebuffer is the one that owns the ring; after stop() the pointer is cleared before the instance dies.
    void releaseScaledLease(uint64_t lease) { zcReleaseScaledLease(lease); }

private:
    bool zcArm() {
        if (fZcArmed) return true;
        using namespace phx::dcnzc;
        if (!fMmio || fMmio->getLength() < kMinMmioBytes) return false;
        const uint32_t fault = zcRead(kRegVmFaultStatus);
        const uint32_t vmidReg = zcRead(kRegHubpVmid0);
        const uint32_t sysLow = zcRead(kRegHubpSysAperLow), sysHigh = zcRead(kRegHubpSysAperHigh);
        const uint32_t l1 = zcRead(kRegHubpL1TlbCntl);
        const uint32_t surfCfg = zcRead(kRegHubpSurfaceConfig);
        const uint32_t cnvcFmt = zcRead(kRegCnvcPixelFormat);
        const uint32_t fbBase = zcRead(kRegFbBase), fbTop = zcRead(kRegFbTop);
        const uint32_t agpBot = zcRead(kRegAgpBot), agpTop = zcRead(kRegAgpTop);
        const uint64_t address = zcAddress(kRegHubpPrimLo, kRegHubpPrimHi);
        const uint64_t earliest = zcAddress(kRegHubpEarliestLo, kRegHubpEarliestHi);
        const uint64_t bytes = round_page_64(static_cast<uint64_t>(fRowBytes) * fHeight);
        if (fault == UINT32_MAX || (fault & 0xffffu) != 0 || vmidReg == UINT32_MAX || (vmidReg & 0xfu) != 0 || address == UINT64_MAX ||
            earliest != address || !zcHubpPeersIdle() ||
            fbBase == UINT32_MAX || fbTop == UINT32_MAX || agpBot == UINT32_MAX || agpTop == UINT32_MAX ||
            sysLow == UINT32_MAX || sysHigh == UINT32_MAX || l1 == UINT32_MAX ||
            surfCfg == UINT32_MAX || cnvcFmt == UINT32_MAX ||
            !addressInFbAperture(address, bytes, {fbBase, fbTop, agpBot, agpTop})) return false;
        for (uint32_t vmid = kFirstVmid; vmid < kFirstVmid + kSlotCount; ++vmid)
            for (uint32_t field = 0; field < kVmCtxStride; ++field)
                if (zcRead(vmCtxBase(vmid) + field) != 0) return false;
        for (uint32_t index = 0; index < kSlotCount; ++index)
            if (!slotVaClearOfApertures(slotVa(index), static_cast<uint64_t>(kMaxPages) * kPageBytes,
                                        {fbBase, fbTop, agpBot, agpTop})) return false;
        fZcHomeAddr = address;
        fZcAperture = {fbBase, fbTop, agpBot, agpTop};
        fZcOrigSysLow = sysLow;
        fZcOrigSysHigh = sysHigh;
        fZcOrigL1Tlb = l1;
        fZcOrigSurfCfg = surfCfg;
        fZcOrigCnvcFmt = cnvcFmt;
        uint32_t low = 0, high = 0;
        computeSystemApertureRegs(fZcAperture, low, high);
        fZcArmed = true;
        if (!zcWrite(kRegHubpSysAperLow, low) || !zcWrite(kRegHubpSysAperHigh, high) ||
            !zcWrite(kRegHubpL1TlbCntl, kL1TlbEnableSysMode3) ||
            !zcApertureCurrent()) {
            if (zcRestoreAperture()) {
                fZcArmed = false;
                fZcHomeAddr = 0;
            }
            return false;
        }
        return true;
    }

    bool zcApertureCurrent() const {
        uint32_t low = 0, high = 0;
        phx::dcnzc::computeSystemApertureRegs(fZcAperture, low, high);
        return zcRead(phx::dcnzc::kRegHubpSysAperLow) == low &&
            zcRead(phx::dcnzc::kRegHubpSysAperHigh) == high &&
            zcRead(phx::dcnzc::kRegHubpL1TlbCntl) == phx::dcnzc::kL1TlbEnableSysMode3;
    }

    int zcFindSlot(uint32_t surfaceID, IOMemoryDescriptor *memory, uint32_t pixelFormat) {
        for (uint32_t index = 0; index < phx::dcnzc::kSlotCount; ++index) {
            const ZcSlot &slot = fZcSlots[index];
            if (slot.active && slot.contextReady && slot.surfaceID == surfaceID &&
                slot.memory == memory && slot.pixelFormat == pixelFormat)
                return static_cast<int>(index);
        }
        return -1;
    }

    // `registryPages`, when non-null, is the canonical backing page list PhxBringup just pinned; the PTEs are built
    // from it (already compared with the descriptor by zcAcquireBackingLocked), never from the descriptor alone.
    int zcAcquireSlot(PhxZeroCopyFlipRequest *request, IOMemoryDescriptor *memory, uint64_t bytes, uint32_t pageCount,
                      const uint64_t *registryPages) {
        int selected = -1;
        bool recycled = false;
        for (uint32_t index = 0; index < phx::dcnzc::kSlotCount; ++index)
            if (!fZcSlots[index].surface && !fZcSlots[index].memory && !fZcSlots[index].contextOwned) {
                selected = static_cast<int>(index);
                break;
            }
        if (selected < 0) {
            // Recycle the least recently used non-front slot once current scanout has latched.
            if (!zcWaitCurrentLatched(50)) { request->status = phx::dcnzc::kLockTimeout; return -1; }
            const uint32_t liveVmid = zcRead(phx::dcnzc::kRegHubpVmid0);
            if (liveVmid == UINT32_MAX) { request->status = phx::dcnzc::kHwNotReady; return -1; }
            const uint32_t activeVmid = liveVmid & 0xfu;
            uint64_t oldestSeq = UINT64_MAX;
            for (uint32_t index = 0; index < phx::dcnzc::kSlotCount; ++index) {
                const uint32_t vmid = phx::dcnzc::kFirstVmid + index;
                if (static_cast<int>(index) == fZcFrontSlot || vmid == activeVmid) continue;
                if (fZcSlots[index].lastUseSeq < oldestSeq) {
                    oldestSeq = fZcSlots[index].lastUseSeq;
                    selected = static_cast<int>(index);
                }
            }
            if (selected < 0) { request->status = phx::dcnzc::kNoEvictableSlot; return -1; }
            const uint32_t victimVmid = phx::dcnzc::kFirstVmid + static_cast<uint32_t>(selected);
            ZcSlot &victim = fZcSlots[selected];
            if (victim.contextOwned && !zcClearContext(victimVmid, victim)) {
                request->status = phx::dcnzc::kCtxTimeout;
                return -1;
            }
            zcReleaseSurface(victim);
            if (victim.pageTableKva) {
                bzero(victim.pageTableKva, phx::dcnzc::kPageTableBytes);
                zcFlushTable(victim);
            }
            recycled = true;
        }
        if (selected < 0) { request->status = phx::dcnzc::kNoEvictableSlot; return -1; }
        if (!zcWaitCurrentLatched(50)) { request->status = phx::dcnzc::kLockTimeout; return -1; }
        ZcSlot &slot = fZcSlots[selected];
        if (!zcEnsurePageTable(slot)) { request->status = phx::dcnzc::kPrepareFailed; return -1; }
        if (!phx::dcnzc::validPhysPage(slot.pageTablePhys) ||
            slot.pageTablePhys > phx::dcnzc::kAddressLimit - phx::dcnzc::kPageTableBytes) {
            request->status = phx::dcnzc::kBadPhysPage;
            return -1;
        }
        OSObject *surface = static_cast<OSObject *>(request->surface);
        if (!surface || !memory) { request->status = phx::dcnzc::kBadArgs; return -1; }
        surface->retain();
        memory->retain();
        if (memory->prepare(kIODirectionOut) != kIOReturnSuccess) {
            memory->release();
            surface->release();
            request->status = phx::dcnzc::kPrepareFailed;
            return -1;
        }
        if (memory->getLength() < bytes) {
            memory->complete(kIODirectionOut);
            memory->release();
            surface->release();
            request->status = phx::dcnzc::kGeometryMismatch;
            return -1;
        }
        bzero(slot.pageTableKva, phx::dcnzc::kPageTableBytes);
        for (uint32_t page = 0; page < pageCount; ++page) {
            IOByteCount segmentLength = 0;
            const uint64_t mdPhys = memory->getPhysicalSegment(static_cast<uint64_t>(page) * phx::dcnzc::kPageBytes,
                                                                &segmentLength, kIOMemoryMapperNone);
            const uint64_t phys = registryPages ? registryPages[page] : mdPhys;
            uint64_t pte = 0;
            if (segmentLength < phx::dcnzc::kPageBytes ||
                (registryPages && phys != mdPhys) ||
                !phx::dcnzc::encodeLeafPte(phys, pte)) {
                memory->complete(kIODirectionOut);
                memory->release();
                surface->release();
                bzero(slot.pageTableKva, phx::dcnzc::kPageTableBytes);
                zcFlushTable(slot);
                request->status = phx::dcnzc::kBadPhysPage;
                return -1;
            }
            slot.pageTableKva[page] = pte;
        }
        const uint32_t contextPages = fCurBufReady ? phx::dcnzc::kMaxPages : pageCount;
        if (fCurBufReady) {
            for (uint32_t curPage = 0; curPage < phx::dcncur::kCursorTotalPages; ++curPage)
                slot.pageTableKva[phx::dcncur::kCursorPageStart + curPage] = fCurPtes[curPage];
        }
        zcFlushTable(slot);
        const uint32_t vmid = phx::dcnzc::kFirstVmid + static_cast<uint32_t>(selected);
        slot.surface = surface;
        slot.memory = memory;
        slot.surfaceID = request->surfaceID;
        slot.pixelFormat = request->pixelFormat;
        slot.prepared = true;
        if (!zcProgramContext(vmid, phx::dcnzc::slotVa(static_cast<uint32_t>(selected)), contextPages,
                              slot.pageTablePhys, slot)) {
            if (slot.contextOwned && zcClearContext(vmid, slot)) {
                zcReleaseSurface(slot);
                bzero(slot.pageTableKva, phx::dcnzc::kPageTableBytes);
                zcFlushTable(slot);
            } else if (!slot.contextOwned) {
                zcReleaseSurface(slot);
                bzero(slot.pageTableKva, phx::dcnzc::kPageTableBytes);
                zcFlushTable(slot);
            }
            request->status = phx::dcnzc::kCtxTimeout;
            return -1;
        }
        slot.active = true;
        slot.contextReady = true;
        slot.lastUseSeq = ++fZcUseSeq;
        if (recycled) OSAddAtomic64(1, &gZcReuses);
        return selected;
    }

    // Called under fZcLock after validating the native request and VM fault state.
    // A native-sized compositor wake frame cannot replace a live scaled front.
    bool zcDeferNativeWakeLocked(const PhxZeroCopyFlipRequest &request, uint64_t bytes,
                                 uint32_t refusalReg) {
        using namespace phx::dcnzc;
        if (refusalReg != kRegHubpViewportDim || request.head != 0 || !request.surfaceID ||
            request.pixelFormat != kPixelFormatBgra || fZcArmed || !fHiDpi.resumed() ||
            mach_absolute_time() >= fHiDpiWakeDeadline || !fModes.count ||
            static_cast<IOMemoryDescriptor *>(request.memoryDescriptor)->getLength() < bytes)
            return false;
        const auto &bound = fHiDpi.boundMode();
        const auto &current = fModes.mode[fModes.current];
        uint32_t leaseHead = 0;
        if (!current.scaled || bound.id != current.id ||
            !fZcScaledLeases.find(fHiDpi.boundLease(), &leaseHead) || leaseHead != request.head)
            return false;
        const auto read = [this](uint32_t reg) { return zcRead(reg); };
        return hubpGeometryReady(current.backingW, current.backingH, current.pitch, read) &&
               zcHubpPeersIdle() && fScanout.frontStillLatched();
    }

    IOReturn zcFlip(PhxZeroCopyFlipRequest *request) {
        if (!fZcLock) return kIOReturnNotReady;
        IOLockLock(fZcLock);
        zcConfirmPresentedLocked();   // a frame programmed last call may have latched since
        // NullMoth P0: a head that is not present, or a panel that is asleep, is not a bad frame. Classify it before
        // any register work and drop it under its own counter, so a dark display never inflates the fallback or
        // latch-timeout totals an operator reads as a scaling failure.
        if (request && request->version == PHX_FB_ABI_ZEROCOPY_VERSION) {
            const phx::dcnzc::DropReason why = phx::dcnzc::classifyRefusal(
                headPresent(), displayAsleep(), true, true, false);
            if (why == phx::dcnzc::DropReason::NoHead || why == phx::dcnzc::DropReason::DisplayAsleep) {
                OSAddAtomic64(1, why == phx::dcnzc::DropReason::NoHead ? &gZcDropNoHead : &gZcDropAsleep);
                request->status = why == phx::dcnzc::DropReason::NoHead ? phx::dcnzc::kHwNotReady
                                                                        : phx::dcnzc::kDisabled;
                gZcLastStatus = request->status;
                // A dark panel still gets HOME if the pipe is armed: the frame is not scanned out either way, and
                // leaving a slot on the pipe through display sleep is what tore the wake frame before.
                IOReturn result = (fZcArmed && why == phx::dcnzc::DropReason::DisplayAsleep) ? zcHomeLocked(false, phx::dcnzc::kHomeReasonSleep)
                                                                                            : kIOReturnNotReady;
                IOLockUnlock(fZcLock);
                return result == kIOReturnSuccess ? kIOReturnNotReady : result;
            }
        }
        if (!gPhxZeroCopy || fZcTripped || fStopping || !request ||
            request->version != PHX_FB_ABI_ZEROCOPY_VERSION || !request->surface || !request->memoryDescriptor ||
            request->plane != 0 || request->head > 3) {
            gZcLastStatus = !gPhxZeroCopy ? phx::dcnzc::kDisabled : (fZcTripped ? phx::dcnzc::kTripped : phx::dcnzc::kBadArgs);
            IOReturn result = (fZcArmed && !gPhxZeroCopy) ? zcHomeLocked(true, phx::dcnzc::kHomeReasonRefusal) : kIOReturnNotReady;
            IOLockUnlock(fZcLock);
            OSAddAtomic64(1, &gZcFallbacks);
            return result == kIOReturnSuccess ? kIOReturnNotOpen : result;
        }
        gZcLastFmt = request->pixelFormat;
        // F3 probe only: record what the compositor actually handed over. This never feeds admission --
        // validSurfaceRequest and the scaled hand-off below decide exactly as before.
        if (request->width && request->height && request->pitch) {
            gZcLastW = request->width; gZcLastH = request->height; gZcLastPitch = request->pitch;
        }
        if (request->width != fWidth || request->height != fHeight) OSAddAtomic64(1, &gZcScaledAttempts);
        request->status = phx::dcnzc::kBadArgs;
        uint64_t bytes = 0;
        uint32_t pageCount = 0;
        if (!phx::dcnzc::validSurfaceRequest(request->pixelFormat, request->width, request->height,
                                             request->pitch, fWidth, fHeight, fRowBytes, bytes, pageCount)) {
            // The scaled HiDPI desktop is not this file's to program: it goes to the #29 DSCL transaction with the
            // verified pages and a retained pin, or the caller keeps its accurate fallback. It is never treated as
            // a geometry mismatch that some other path could CPU-scale.
            if (phx::dcnzc::isScaledHidpiBacking(request->width, request->height, request->pitch,
                                                request->pixelFormat)) {
                IOMemoryDescriptor *scaledMemory = static_cast<IOMemoryDescriptor *>(request->memoryDescriptor);
                const IOReturn scaled = zcHandOffScaledLocked(request, scaledMemory);
                IOLockUnlock(fZcLock);
                if (scaled != kIOReturnSuccess) OSAddAtomic64(1, &gZcFallbacks);
                return scaled;
            }
            uint32_t dummyDcnFmt = 0;
            const bool formatSupported = phx::dcnzc::dcnPixelFormatFor(request->pixelFormat, dummyDcnFmt);
            request->status = formatSupported ? phx::dcnzc::kGeometryMismatch : phx::dcnzc::kUnsupportedFormat;
            // Format and geometry are counted apart from a latch timeout and from each other: an operator reading
            // these knows whether the compositor handed an unscannable pixel format or the wrong size.
            OSAddAtomic64(1, formatSupported ? &gZcDropGeometry : &gZcDropFormat);
            gZcLastStatus = request->status;
            IOReturn home = zcHomeLocked(false, phx::dcnzc::kHomeReasonRefusal);
            IOLockUnlock(fZcLock);
            OSAddAtomic64(1, &gZcFallbacks);
            return home == kIOReturnSuccess ? kIOReturnUnsupported : home;
        }
        const uint32_t fault = zcRead(phx::dcnzc::kRegVmFaultStatus);
        if (fault == UINT32_MAX || (fault & 0xffffu) != 0) {
            fZcTripped = true;
            phxAccelZcNoteZeroCopyFault();
            gPhxZeroCopy = 0;
            // A VM fault is a reset-class event: a terminal proof from an
            // earlier gate-off period must not survive it.
            fZcHomeCoordinator.invalidate();
            fZcRetainedHomeAddr = 0;
            fZcRetainedHomeFmt = 0;
            zcPublishHomeRequest(fZcHomeCoordinator.request());
            OSAddAtomic64(1, &gZcFaults);
            request->status = phx::dcnzc::kVmFault;
            gZcLastStatus = request->status;
            IOReturn home = zcHomeLocked(true, phx::dcnzc::kHomeReasonFault);
            IOLockUnlock(fZcLock);
            OSAddAtomic64(1, &gZcFallbacks);
            return home == kIOReturnSuccess ? kIOReturnError : home;
        }
        if (fZcArmed && !zcApertureCurrent()) {
            OSAddAtomic64(1, &gZcNotReadyAperture);
            request->status = phx::dcnzc::kHwNotReady;
            gZcLastStatus = request->status;
            IOReturn home = zcHomeLocked(true, phx::dcnzc::kHomeReasonRefusal);
            IOLockUnlock(fZcLock);
            OSAddAtomic64(1, &gZcFallbacks);
            return home == kIOReturnSuccess ? kIOReturnNotReady : home;
        }
        // The predicate returns immediately on a failure. Remember its existing
        // last read so the diagnostic cannot mistake a later read for the refusal.
        uint32_t lastGeometryReg = 0, lastGeometryValue = 0;
        const bool geometryReady = phx::dcnzc::hubpGeometryReady(fWidth, fHeight, fRowBytes,
                [this, &lastGeometryReg, &lastGeometryValue](uint32_t reg) {
                    lastGeometryReg = reg;
                    lastGeometryValue = zcRead(reg);
                    return lastGeometryValue;
                }, false, true);
        if (!geometryReady && zcDeferNativeWakeLocked(*request, bytes, lastGeometryReg)) {
            request->status = phx::dcnzc::kScaledWakeDeferred;
            gZcLastStatus = request->status;
            OSAddAtomic64(1, &gZcScaledWakeDeferred);
            IOLockUnlock(fZcLock);
            return kIOReturnNotReady;
        }
        if (!geometryReady || !zcHubpPeersIdle()) {
            const bool reportGeometry = !geometryReady && gZcNotReadyGeometry < 8;
            const unsigned mode = fModes.count ? fModes.mode[fModes.current].id : 0u;
            const bool resumePending = fHiDpi.resumed();
            const bool scaledArmed = fScanout.armed();
            const bool scaledPending = fHiDpi.framePending();
            const bool scaledLease = fHiDpi.boundLease() != 0;
            const unsigned width = request->width, height = request->height, pitch = request->pitch;
            const unsigned rasterW = fWidth, rasterH = fHeight, rasterPitch = fRowBytes;
            const unsigned format = request->pixelFormat;
            const SInt64 refusal = gZcNotReadyGeometry + 1;
            OSAddAtomic64(1, geometryReady ? &gZcNotReadyPeer : &gZcNotReadyGeometry);
            request->status = phx::dcnzc::kHwNotReady;
            gZcLastStatus = request->status;
            IOReturn home = zcHomeLocked(true, phx::dcnzc::kHomeReasonRefusal);
            IOLockUnlock(fZcLock);
            OSAddAtomic64(1, &gZcFallbacks);
            if (reportGeometry) {
                char key[40], record[208];
                snprintf(key, sizeof key, "PhxFBHUBPGeometryRefusal%lld", (long long)refusal);
                snprintf(record, sizeof record,
                         "reg=0x%x got=0x%x mode=0x%x resume=%u armed=%u pending=%u lease=%u "
                         "request=%ux%u/%u format=0x%x raster=%ux%u/%u",
                         lastGeometryReg, lastGeometryValue, mode, (unsigned)resumePending,
                         (unsigned)scaledArmed, (unsigned)scaledPending, (unsigned)scaledLease,
                         width, height, pitch, format, rasterW, rasterH, rasterPitch);
                setProperty(key, record);
                PFBLOG("HUBP geometry refusal #%lld %s", (long long)refusal, record);
            }
            return home == kIOReturnSuccess ? kIOReturnNotReady : home;
        }
        const uint32_t entryFlip = zcRead(phx::dcnzc::kRegHubpFlipCtl);
        if (entryFlip == UINT32_MAX) {
            OSAddAtomic64(1, &gZcNotReadyFlipRead);
            request->status = phx::dcnzc::kHwNotReady;
            gZcLastStatus = request->status;
            IOReturn home = zcHomeLocked(true, phx::dcnzc::kHomeReasonRefusal);
            IOLockUnlock(fZcLock);
            OSAddAtomic64(1, &gZcFallbacks);
            return home == kIOReturnSuccess ? kIOReturnNotReady : home;
        }
        if (entryFlip & phx::dcnzc::kFlipPending) {
            OSAddAtomic64(1, &gZcPendingWaits);
            if (!zcWaitCurrentLatched(25)) {
                OSAddAtomic64(1, &gZcNotReadyPending);
                zcDropPendingLocked();
                request->status = phx::dcnzc::kHwNotReady;
                gZcLastStatus = request->status;
                IOReturn home = zcHomeLocked(false, phx::dcnzc::kHomeReasonRefusal);
                IOLockUnlock(fZcLock);
                OSAddAtomic64(1, &gZcFallbacks);
                return home == kIOReturnSuccess ? kIOReturnNotReady : home;
            }
            // The wait above observed the pending frame's OWN latch (programmed == EARLIEST_INUSE, pending
            // clear): report it now, before this call programs anything else.
            zcConfirmPresentedLocked();
            zcDropPendingLocked();
        }
        if (!zcArm()) {
            request->status = phx::dcnzc::kApertureConflict;
            gZcLastStatus = request->status;
            IOReturn home = fZcArmed ? zcHomeLocked(true, phx::dcnzc::kHomeReasonRefusal) : kIOReturnSuccess;
            IOLockUnlock(fZcLock);
            OSAddAtomic64(1, &gZcFallbacks);
            return home == kIOReturnSuccess ? kIOReturnNotReady : home;
        }
        IOMemoryDescriptor *memory = static_cast<IOMemoryDescriptor *>(request->memoryDescriptor);
        uint32_t targetDcnFmt = phx::dcnzc::kDcnFormatArgb8888;
        (void)phx::dcnzc::dcnPixelFormatFor(request->pixelFormat, targetDcnFmt);
        int slotIndex = zcFindSlot(request->surfaceID, memory, request->pixelFormat);
        uint32_t presentRef = 0;
        uint64_t presentSeq = 0, lease = 0;
        bool presentAttempted = false, havePresent = false;
        if (slotIndex < 0) {
            // A new slot's page table is built from the registry's pinned pages when the transaction carries a
            // composited version; otherwise the existing descriptor path is unchanged.
            presentAttempted = true;
            havePresent = zcTransactionPresent(request, &presentRef, &presentSeq) &&
                          zcAcquireBackingLocked(request, memory, pageCount, &presentRef, &lease);
            slotIndex = zcAcquireSlot(request, memory, bytes, pageCount, havePresent ? fZcPhysPages : nullptr);
            if (slotIndex < 0) {
                if (lease) zcReleasePin(lease, request->head);   // nothing was programmed with it
                if (request->status == phx::dcnzc::kBadArgs) request->status = phx::dcnzc::kNoEvictableSlot;
                gZcLastStatus = request->status;
                IOReturn home = zcHomeLocked(false, phx::dcnzc::kHomeReasonRefusal);
                IOLockUnlock(fZcLock);
                OSAddAtomic64(1, &gZcFallbacks);
                return home == kIOReturnSuccess ? kIOReturnBusy : home;
            }
        }
        const uint64_t address = phx::dcnzc::slotVa(static_cast<uint32_t>(slotIndex));
        const uint32_t vmid = phx::dcnzc::kFirstVmid + static_cast<uint32_t>(slotIndex);
        fZcSlots[slotIndex].lastUseSeq = ++fZcUseSeq;
        if (slotIndex != fZcFrontSlot || (zcRead(phx::dcnzc::kRegHubpVmid0) & 0xfu) != vmid ||
            zcAddress(phx::dcnzc::kRegHubpPrimLo, phx::dcnzc::kRegHubpPrimHi) != address ||
            (zcRead(phx::dcnzc::kRegHubpSurfaceConfig) & phx::dcnzc::kFormatMask) != targetDcnFmt) {
            // The transaction's own version, resolved at the display-pipe entry that selected this IOSurface.
            // No answer means the flip still runs but carries no Presented evidence.
            if (!presentAttempted) {
                havePresent = zcTransactionPresent(request, &presentRef, &presentSeq) &&
                              zcAcquireBackingLocked(request, memory, pageCount, &presentRef, &lease);
            }
            if (!havePresent) OSAddAtomic64(1, &gZcPresentUnresolved);
            const bool latched = zcWaitCurrentLatched(50);
            if (latched) {
                // The wait observed the frame programmed LAST call latch; report it before replacing it.
                zcConfirmPresentedLocked();
            }
            zcDropPendingLocked();
            if (!latched || !zcFlipTo(vmid, address, targetDcnFmt)) {
                if (lease) zcRetainOrphanPin(lease, request->head);   // released only by a confirmed HOME
                // A programmed frame whose own latch did not confirm is its OWN fault, counted separately from
                // format/geometry and from the general fallback total.
                OSAddAtomic64(1, &gZcDropLatchTimeout);
                request->status = phx::dcnzc::kLockTimeout;
                gZcLastStatus = request->status;
                IOReturn home = zcHomeLocked(true, phx::dcnzc::kHomeReasonRefusal);
                IOLockUnlock(fZcLock);
                OSAddAtomic64(1, &gZcFallbacks);
                return home == kIOReturnSuccess ? kIOReturnBusy : home;
            }
            fZcFrontSlot = slotIndex;
            if (havePresent) {
                fZcPending = ZcPendingPresent{};
                fZcPending.seq = presentSeq;
                fZcPending.address = address;
                fZcPending.surfaceID = request->surfaceID;
                fZcPending.plane = request->plane;
                fZcPending.head = request->head;
                fZcPending.backingRef = presentRef;
                fZcPending.vmid = vmid;
                fZcPending.identity = request->surface;
                fZcPending.lease = lease;
                fZcPending.valid = true;
            } else if (lease) {
                zcRetainOrphanPin(lease, request->head);
            }
        }
        request->status = phx::dcnzc::kOk;
        gZcLastStatus = request->status;
        IOLockUnlock(fZcLock);
        OSAddAtomic64(1, &gZcFlips);
        return kIOReturnSuccess;
    }

    void zcCleanupPageTables() {
        for (uint32_t index = 0; index < phx::dcnzc::kSlotCount; ++index) {
            ZcSlot &slot = fZcSlots[index];
            if (slot.contextOwned || slot.memory || slot.surface) continue;
            if (slot.pageTable) {
                slot.pageTable->complete();
                slot.pageTable->release();
            }
            slot.pageTable = nullptr;
            slot.pageTableKva = nullptr;
            slot.pageTablePhys = 0;
        }
    }

    void poolInit() {
        for (uint64_t bytes : kPoolTry) {
            IOBufferMemoryDescriptor *b = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
                kIODirectionInOut | kIOMemoryPhysicallyContiguous, bytes, 0x0000FFFFFFFFF000ull);
            if (b && b->prepare() != kIOReturnSuccess) OSSafeReleaseNULL(b);
            if (!b) continue;
            fPoolRange = IORangeAllocator::withRange(bytes, PAGE_SIZE, 0, IORangeAllocator::kLocking);
            if (!fPoolRange) { b->complete(); b->release(); continue; }   // try a smaller pool
            fPool = b; fPoolKva = (uint8_t *)b->getBytesNoCopy(); fPoolBytes = bytes;
            fPoolPhys = b->getPhysicalSegment(0, nullptr, kIOMemoryMapperNone);
            PFBLOG("VRAM pool: %llu MB at phys 0x%llx", bytes >> 20, fPoolPhys);
            return;
        }
        PFBLOG("VRAM pool: no contiguous run of %llu MB or less, every allocation on its own", kPoolTry[2] >> 20);
    }
    void poolFree() {
        OSSafeReleaseNULL(fPoolRange);
        if (fPool) { fPool->complete(); OSSafeReleaseNULL(fPool); }
        fPoolKva = nullptr; fPoolPhys = fPoolBytes = 0;
    }
    bool poolAlloc(NVRMVramRequest *r, uint64_t bytes) {
        IORangeScalar off = 0;
        if (!fPoolRange || !fPoolRange->allocate(bytes, &off, PAGE_SIZE)) return false;
        IOSubMemoryDescriptor *s = IOSubMemoryDescriptor::withSubRange(fPool, off, bytes, kIODirectionInOut);
        if (!s) { fPoolRange->deallocate(off, bytes); return false; }
        bzero(fPoolKva + off, bytes);
        r->handle = s; r->kva = fPoolKva + off; r->actualSize = bytes; r->allocationCookie = 0;
        r->phys = fPoolPhys + off;
        return true;
    }

    IOReturn vramAlloc(NVRMVramRequest *r) {
        if (!r || r->version != NVRM_VRAM_ABI_VERSION || !r->size) return kIOReturnBadArgument;
        const uint64_t bytes = round_page_64(r->size);
        if ((uint64_t)OSAddAtomic64((SInt64)bytes, &fVramBytes) + bytes > kVramCap) {
            OSAddAtomic64(-(SInt64)bytes, &fVramBytes);
            if (fRmLogged++ < 16) PFBLOG("VRAM: %llu bytes refused, %lld already out (cap %llu)", bytes, fVramBytes, kVramCap);
            return kIOReturnNoMemory;
        }
        if (poolAlloc(r, bytes)) {
            r->mappedTotal = (uint64_t)fVramBytes;
            if (fRmLogged++ < 16) PFBLOG("VRAM: %llu bytes at phys 0x%llx from the pool (%lld out)", bytes, r->phys, fVramBytes);
            return kIOReturnSuccess;
        }
        IOBufferMemoryDescriptor *b = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
            kIODirectionInOut | kIOMemoryPhysicallyContiguous, bytes, 0x0000FFFFFFFFF000ull);
        if (b && b->prepare() != kIOReturnSuccess) OSSafeReleaseNULL(b);
        if (!b) {
            OSAddAtomic64(-(SInt64)bytes, &fVramBytes);
            if (fRmLogged++ < 16) PFBLOG("VRAM: no contiguous %llu bytes", bytes);
            return kIOReturnNoMemory;
        }
        bzero(b->getBytesNoCopy(), bytes);
        r->handle = b; r->kva = b->getBytesNoCopy(); r->actualSize = bytes; r->allocationCookie = 0;
        r->phys = b->getPhysicalSegment(0, nullptr, kIOMemoryMapperNone);
        r->mappedTotal = (uint64_t)fVramBytes;
        if (fRmLogged++ < 16) PFBLOG("VRAM: %llu bytes at phys 0x%llx (%lld out)", bytes, r->phys, fVramBytes);
        return kIOReturnSuccess;
    }
    IOReturn vramFree(NVRMVramRequest *r) {
        if (!r || r->version != NVRM_VRAM_ABI_VERSION) return kIOReturnBadArgument;
        if (IOSubMemoryDescriptor *s = OSDynamicCast(IOSubMemoryDescriptor, (OSObject *)r->handle)) {
            // Validate the handle as integers before the range allocator sees it: subtracting a pointer that need not
            // point into the pool is undefined, and the old `off + len` check could wrap. Either one could hand the
            // allocator a partial or foreign extent to release. Pool allocations are page-granular and never zero.
            const uint64_t kva = (uint64_t)(uintptr_t)r->kva, base = (uint64_t)(uintptr_t)fPoolKva;
            const uint64_t len = s->getLength();
            if (!fPoolRange || !fPoolKva || kva < base || !phx780m::poolReleaseValid(kva - base, len, fPoolBytes)) {
                PFBLOG("VRAM: release refused: kva 0x%llx len 0x%llx outside the %llu-byte pool", kva, len, fPoolBytes);
                return kIOReturnBadArgument;
            }
            const uint64_t off = kva - base;
            OSAddAtomic64(-(SInt64)len, &fVramBytes);
            fPoolRange->deallocate(off, len);
            s->release();
            return kIOReturnSuccess;
        }
        IOBufferMemoryDescriptor *b = OSDynamicCast(IOBufferMemoryDescriptor, (OSObject *)r->handle);
        if (!b) return kIOReturnBadArgument;
        OSAddAtomic64(-(SInt64)b->getLength(), &fVramBytes);
        b->complete(); b->release();
        return kIOReturnSuccess;
    }
    IOReturn rmCall(const OSSymbol *fn, void *p1) {
        if (fn->isEqualTo(NVRM_GPUVA_FN_HANDLES)) {
            NVRMRmHandles *h = (NVRMRmHandles *)p1;
            if (!h || h->version != NVRM_GPUVA_ABI_VERSION) return kIOReturnBadArgument;
            h->kapiDevice = this; h->hClient = 0x50480001; h->hDevice = 0x50480002; h->hSubDevice = 0x50480003;
            return kIOReturnSuccess;
        }
        NVRMGpuVaRequest *g = (NVRMGpuVaRequest *)p1;
        if (!g || g->version != NVRM_GPUVA_ABI_VERSION) return kIOReturnBadArgument;
        if (fn->isEqualTo(NVRM_GPUVA_FN_ALLOC)) {
            const uint64_t len = round_page_64(g->size);
            uint64_t align = g->align > PAGE_SIZE ? g->align : PAGE_SIZE;
            if (align & (align - 1)) align = PAGE_SIZE;
            IORangeScalar off = 0;
            if (!fVa || !len || !fVa->allocate(len, &off, align)) { g->status = 1; return kIOReturnNoSpace; }
            g->gpuva = kVaBase + off; g->hVirt = (unsigned)OSIncrementAtomic(&fHandles) + 1; g->status = 0;
            return kIOReturnSuccess;
        }
        if (fn->isEqualTo(NVRM_GPUVA_FN_MAP)) {   // nothing to map: no GPU work reaches these surfaces
            g->hMemory = (unsigned)OSIncrementAtomic(&fHandles) + 1; g->status = 0;
            return kIOReturnSuccess;
        }
        if (fn->isEqualTo(NVRM_GPUVA_FN_FREE)) {
            if (!(g->flags & NVRM_GPUVA_FLAG_UNMAP_ONLY) && fVa && g->gpuva >= kVaBase && g->gpuva - kVaBase < kVaSize)
                fVa->deallocate(g->gpuva - kVaBase, round_page_64(g->size));
            g->status = 0;
            return kIOReturnSuccess;
        }
        return kIOReturnUnsupported;
    }

    bool otgNextVblDeadline(bool periodic, uint64_t &deadlineOut) const {
        const uint64_t frameNs = __atomic_load_n(&fFrameNs, __ATOMIC_ACQUIRE);
        if (!__atomic_load_n(&gVblHwPll, __ATOMIC_ACQUIRE) ||
            __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) ||
            displayAsleep() || !fMmio || !frameNs) {
            return false;
        }
        phx::vblpll::Sample s{};
        s.otgControl = zcRead(phx::vblpll::kRegOtgControl);
        if (s.otgControl == UINT32_MAX || !(s.otgControl & 1u)) return false;
        s.hTotalRaw = zcRead(phx::vblpll::kRegOtgHTotal);
        s.vTotalRaw = zcRead(phx::vblpll::kRegOtgVTotal);
        s.vBlankRaw = zcRead(phx::vblpll::kRegOtgVBlankStartEnd);
        const uint64_t now = mach_absolute_time();
        s.positionRaw = zcRead(phx::vblpll::kRegOtgStatusPosition);
        s.frameNs = frameNs;

        uint64_t delayNs = 0;
        if (!phx::vblpll::computeDelayNs(s, periodic, delayNs)) return false;
        uint64_t delayAbs = 0;
        nanoseconds_to_absolutetime(delayNs, &delayAbs);
        deadlineOut = now + delayAbs;
        return true;
    }

public:
    bool hubpZeroCopyFlipPending() const {
        if (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) || displayAsleep() || !fMmio)
            return false;
        const uint32_t flip = zcRead(phx::dcnzc::kRegHubpFlipCtl);
        return flip != UINT32_MAX && (flip & phx::dcnzc::kFlipPending) != 0u;
    }
private:

    static void vblFire(OSObject *p0, IOTimerEventSource *) {
        PhxAMDFB *me = (PhxAMDFB *)p0;
        if (__atomic_load_n(&me->fStopping, __ATOMIC_ACQUIRE)) return;
        const uint64_t at = mach_absolute_time(), due = me->fVblNext;
        uint64_t near; nanoseconds_to_absolutetime(50000, &near);
        if (gVblStaged && due > at + near) { me->fVblTimer->wakeAtTime(due); return; }   // an early stage
        if (due && at > due) {
            uint64_t ns; absolutetime_to_nanoseconds(at - due, &ns);
            const SInt64 us = (SInt64)(ns / 1000);
            OSAddAtomic64(us, &gVblLateUsSum);
            if (us > gVblLateUsMax) gVblLateUsMax = us;
        }
        OSAddAtomic64(1, &gVblN);
        gPhxVblLastAbs = due ? due : at;   // the vblank this tick stands for
        __atomic_add_fetch(&gPhxVblSeq, 1, __ATOMIC_RELEASE);
        for (const Irq &q : me->fVbl) {
            const IOFBInterruptProc proc = __atomic_load_n(&q.proc, __ATOMIC_ACQUIRE);
            if (proc) proc(q.target, q.ref);
        }
        uint64_t hwNext = 0;
        const uint64_t now = mach_absolute_time();
        if (me->otgNextVblDeadline(true, hwNext)) {
            me->fVblNext = hwNext;
            OSAddAtomic64(1, &gVblHwLocked);
        } else {
            uint64_t period; nanoseconds_to_absolutetime(me->fFrameNs, &period);
            me->fVblNext = (me->fVblNext && me->fVblNext + period > now) ? me->fVblNext + period : now + period;
        }
        uint64_t lead; nanoseconds_to_absolutetime(1500000, &lead);
        me->fVblTimer->wakeAtTime((gVblStaged && me->fVblNext > now + lead) ? me->fVblNext - lead : me->fVblNext);
    }

    static IOReturn vblRetire(OSObject *owner, void *, void *, void *, void *) {
        PhxAMDFB *me = (PhxAMDFB *)owner;
        // runAction holds the same gate as the timer action: an in-flight action
        // has returned before its pending successor is disabled and detached.
        me->fVblTimer->disable();
        me->fVblTimer->cancelTimeout();
        me->fVblWorkLoop->removeEventSource(me->fVblTimer);
        return kIOReturnSuccess;
    }

    // The firmware lit the panel at its native refresh, which the VBL timer and the mode must report: they said 60 Hz while
    // the panel scanned at 120 (OTG frame counter: 392 frames in 3.28 s), and WindowServer composited at 60 fps (2026-10-20).
    // Read-only: OTG0's H/V totals (DCN 3.1.4: segment 2 base 0x34c0 + 0x1b2a / 0x1b2f) and its frame counter (+0x1b4c)
    // over ~2 s, snapped to a standard rate when within the existing 2 %.
    // Integer frame-counter endpoints can differ by one frame: at 120 Hz,
    // 200 ms has ~4.2 % quantization, but 2 s has ~0.42 % (and ~1.04 % at
    // the lowest snapped rate, 48 Hz). Use actual elapsed time after sleeping.
    // Pure OTG0 live refresh/timing probe (read-only BAR5 access, sleeps sleepMs ms).
    bool probeOtg0Timing(uint32_t sleepMs, uint32_t &mhzOut, uint32_t &htOut, uint32_t &vtOut,
                         phx::PanelTiming &ptOut, bool &ptValidOut) {
        mhzOut = htOut = vtOut = 0;
        ptOut = {};
        ptValidOut = false;
        IOMemoryMap *mm = fPCI ? fPCI->mapDeviceMemoryWithRegister(kIOPCIConfigBaseAddress5) : nullptr;
        if (!mm || mm->getLength() < 0x5100u * 4) { OSSafeReleaseNULL(mm); return false; }
        const volatile uint32_t *r = (const volatile uint32_t *)mm->getVirtualAddress();
        const auto timingBefore = phx::readOtgTiming(r);
        const uint32_t ctl = r[0x34c0 + 0x1b41], ht = (r[0x34c0 + 0x1b2a] & 0x7fffu) + 1u, vt = (r[0x34c0 + 0x1b2f] & 0x7fffu) + 1u;
        const uint32_t c0 = r[0x34c0 + 0x1b4c] & 0xffffffu; const uint64_t t0 = mach_absolute_time();
        IOSleep(sleepMs);
        const uint32_t c1 = r[0x34c0 + 0x1b4c] & 0xffffffu; const uint64_t t1 = mach_absolute_time();
        const auto timingAfter = phx::readOtgTiming(r);
        mm->release();
        uint64_t ns; absolutetime_to_nanoseconds(t1 - t0, &ns);
        const uint32_t frames = (c1 - c0) & 0xffffffu;
        if (!(ctl & 1u) || !ns || frames < 4 || ht < 100 || vt < 100) {
            PFBLOG("refresh: OTG0 not running (ctl 0x%x, %u frames)", ctl, frames);
            return false;
        }
        uint32_t mhz = (uint32_t)(((uint64_t)frames * 1000000000000ull) / ns);
        static const uint32_t kStd[] = { 48000, 50000, 60000, 75000, 90000, 100000, 120000, 144000, 165000, 240000 };
        for (uint32_t k : kStd) if (mhz > k * 49 / 50 && mhz < k * 51 / 50) { mhz = k; break; }
        if (mhz < 24000 || mhz > 360000) {
            PFBLOG("refresh: %u mHz measured, out of range", mhz);
            return false;
        }
        mhzOut = mhz; htOut = ht; vtOut = vt;
        ptValidOut = phx::decodePanelTiming(timingBefore, timingAfter, fWidth, fHeight, mhz, ptOut);
        PFBLOG("detailed timing: %s (clock estimated from measured refresh)", ptValidOut ? "validated" : "unavailable; legacy fallback");
        PFBLOG("refresh: OTG0 %ux%u totals, %u frames in %llu us -> %u.%03u Hz", ht, vt, frames, ns / 1000, mhz / 1000, mhz % 1000);
        return true;
    }

    void measureRefresh() {
        uint32_t mhz = 0, ht = 0, vt = 0;
        phx::PanelTiming pt{};
        bool ptValid = false;
        if (!probeOtg0Timing(2000, mhz, ht, vt, pt, ptValid)) {
            PFBLOG("refresh: probe unavailable, 60 Hz assumed");
            return;
        }
        fRefreshMilliHz = mhz; fHTotal = ht; fVTotal = vt;
        fNativeRefreshMilliHz = mhz; fNativeHTotal = ht; fNativeVTotal = vt;
        __atomic_store_n(&fFrameNs, 1000000000000ull / mhz, __ATOMIC_RELEASE);
        fPanelTiming = pt;
        fPanelTimingValid = ptValid;
    }

    bool tryReadEdidSizeFromEntry(IORegistryEntry *entry, phx::panelsize::Size &out, bool *usedQuirkOut = nullptr) {
        if (!entry) return false;
        static const char *const kEdidKeys[] = { kIODisplayEDIDKey, kIODisplayEDIDOriginalKey };
        for (const char *key : kEdidKeys) {
            OSObject *obj = entry->copyProperty(key);
            const auto *data = OSDynamicCast(OSData, obj);
            phx::panelsize::Size size{};
            bool usedQuirk = false;
            const bool ok = data && data->getBytesNoCopy() &&
                phx::panelsize::fromEdidWithQuirk(static_cast<const uint8_t *>(data->getBytesNoCopy()),
                                                  data->getLength(), fWidth, fHeight,
                                                  &fMachineQuirk, size, &usedQuirk);
            OSSafeReleaseNULL(obj);
            if (ok) {
                out = size;
                if (usedQuirkOut) *usedQuirkOut = usedQuirk;
                return true;
            }
        }
        return false;
    }

    void commitPanelSize(const phx::panelsize::Size &size, bool usedQuirk = false) {
        const phx::panelsize::Size before{fPanelWidthMm, fPanelHeightMm};
        if (phx::panelsize::same(before, size)) return;
        fPanelWidthMm = size.widthMm;
        fPanelHeightMm = size.heightMm;
        fPanelSizeUsedQuirk = usedQuirk;
        setProperty("PhxFBPanelWidthMm", fPanelWidthMm, 32);
        setProperty("PhxFBPanelHeightMm", fPanelHeightMm, 32);
        setProperty("PhxFBPanelSizeSource", usedQuirk ? "quirk-fallback" : "edid");
        PFBLOG("panel physical size (%s): %ux%u mm", usedQuirk ? "quirk-fallback" : "EDID", fPanelWidthMm, fPanelHeightMm);
        // A late transition from unknown (0x0) to a complete size after the framebuffer has
        // built IOFBConfig needs the same connect + display-dims refresh the 10-bit gate uses;
        // otherwise CoreDisplay never re-reads imageWidth/imageHeight from getInformation.
        if (phx::panelsize::needsLateAttachNotify(true, before, size)) {
            __atomic_store_n(&fPanelSizeNotifyPending, true, __ATOMIC_RELEASE);
            maybeSchedulePanelSizeNotify();
        }
    }

    void refreshPanelSizeFromEdid(IORegistryEntry *preferred = nullptr) {
        if (fPanelWidthMm && fPanelHeightMm) return;
        phx::panelsize::Size found{};
        bool usedQuirk = false;
        bool ok = tryReadEdidSizeFromEntry(preferred, found, &usedQuirk);
        if (!ok) ok = tryReadEdidSizeFromEntry(this, found, &usedQuirk);
        if (!ok) {
            if (OSIterator *children = getChildIterator(gIOServicePlane)) {
                while (!ok) {
                    OSObject *childObj = children->getNextObject();
                    if (!childObj) break;
                    IORegistryEntry *child = OSDynamicCast(IORegistryEntry, childObj);
                    if (!child) continue;
                    ok = tryReadEdidSizeFromEntry(child, found, &usedQuirk);
                    if (!ok) {
                        if (OSIterator *grand = child->getChildIterator(gIOServicePlane)) {
                            while (!ok) {
                                OSObject *grandObj = grand->getNextObject();
                                if (!grandObj) break;
                                ok = tryReadEdidSizeFromEntry(OSDynamicCast(IORegistryEntry, grandObj), found, &usedQuirk);
                            }
                            grand->release();
                        }
                    }
                }
                children->release();
            }
        }
        if (!ok && fPCI) ok = tryReadEdidSizeFromEntry(fPCI, found, &usedQuirk);
        if (ok) commitPanelSize(found, usedQuirk);
    }

public:
    // the backlight as 0..kBlMax logical level (inverse-mapped through the active curve); false without a running PWM
    bool backlightRead(uint32_t *level) {
        if (!fMmio || !level) return false;
        volatile uint32_t *r = (volatile uint32_t *)fMmio->getVirtualAddress();
        const uint32_t pc = r[kBlPeriod], period = pc & 0xffff, bits = (pc >> 16) & 0xf, cntl = r[kBlCntl];
        const uint64_t full = bits ? ((uint64_t)0x10000 * period) >> bits : 0;
        if (!full || !(cntl >> 31)) return false;
        const uint64_t frac64 = ((uint64_t)(cntl & 0xffff) * phx::backlight::kDutyFracFull + (full / 2u)) / full;
        const uint32_t frac = frac64 > phx::backlight::kDutyFracFull
                                  ? phx::backlight::kDutyFracFull
                                  : static_cast<uint32_t>(frac64);
        *level = phx::backlight::dutyFracToLevel(frac, kBlMax, phxBlActiveCurve(),
                                                 phx::backlight::kDefaultMinDutyFrac);
        return true;
    }
    // level 0 is dark, as on a MacBook: AppleBacklightDisplay puts the panel to sleep with brightness 0
    bool backlightWrite(uint32_t level) {
        if (!fMmio) return false;
        volatile uint32_t *r = (volatile uint32_t *)fMmio->getVirtualAddress();
        if (level > kBlMax) level = kBlMax;
        const uint64_t frac = phx::backlight::levelToDutyFrac(
            level, kBlMax, phxBlActiveCurve(), phx::backlight::kDefaultMinDutyFrac);   // 16.16
        bool any = false;
        for (uint32_t q : kBlSeqs) {
            const uint32_t pc = r[kBlPeriod + q], period = pc & 0xffff, bits = (pc >> 16) & 0xf;
            if (!period || !bits || !(r[kBlCntl + q] >> 31)) continue;
            const uint64_t duty = frac * period;
            uint32_t cnt = (uint32_t)((duty >> bits) & 0xffff) + (uint32_t)((duty >> (bits - 1)) & 1);
            if (cnt > 0xffff) cnt = 0xffff;
            r[kBlLock + q] = r[kBlLock + q] | 0x80000000u | 1u;                 // IGNORE_MASTER_LOCK_EN, REG_LOCK
            r[kBlCntl + q] = (r[kBlCntl + q] & ~0xffffu) | cnt;                 // BL_ACTIVE_INT_FRAC_CNT
            r[kBlLock + q] = (r[kBlLock + q] | 0x80000000u) & ~1u;
            for (int i = 0; i < 100 && (r[kBlLock + q] & 0x100); i++) IODelay(100);   // REG_UPDATE_PENDING
            any = true;
        }
        return any;
    }
    // A head is "present" when this panel's raster was published and the framebuffer is still live; the zero-copy
    // path has one head and the request already names it. A frame for any other head is not this display's to drop
    // on, so it keeps the ordinary path.
    bool headPresent() const { return fWidth && fHeight && fRowBytes && !fStopping; }
    // Display sleep is a display state, not a fault: a dark panel drops frames under its own counter instead of
    // reaching the latch-timeout or fallback totals. Set from both the display-power and system-power paths.
    bool fDisplayAsleep = false;
    // Layer 3: one hold per power source, so duplicate or nested power transitions resume exactly
    // the hold they took and never decrement another caller's quiesce.
    bool fPowerStateAsyncHeld = false;
    bool fAttrPowerAsyncHeld = false;
    // Display sleep left the backlight lit over a black or torn frame (2026-10-25). Item #38 separates the
    // persistent user brightness from every transient level: fBlPower.userBrightness() is the only saved target,
    // while a brightness 0 / powered-down connection dims the panel without touching it.
    //
    // The diagnostic is published from a locked snapshot only after fBlLock is dropped, exactly like
    // PhxFBHwCurDiag: setProperty() may allocate, and a reader must never see a half-updated pair.
    phx::backlight::Diag snapshotBacklightLocked() const {
        phx::backlight::Diag d = fBlPower.snapshot();
        d.curveMode = phxBlActiveCurve();
        d.minDutyFrac = phx::backlight::kDefaultMinDutyFrac;
        return d;
    }
    void publishBacklightDiag(const phx::backlight::Diag &d) {
        char diag[192];
        phx::backlight::formatDiag(d, diag, static_cast<unsigned>(sizeof diag));
        setProperty("PhxFBBacklightDiag", diag);
    }
    // Perform a state-machine request against the existing AMD eDP PWM path. Caller holds fBlLock.
    bool applyBacklightLocked(const phx::backlight::Request &r) {
        switch (r.action) {
        case phx::backlight::Action::kWrite: return backlightWrite(r.level);
        case phx::backlight::Action::kWriteZero: return backlightWrite(0);
        case phx::backlight::Action::kNone: return true;
        }
        return true;
    }
    bool backlightSet(uint32_t level) {
        if (!fBlLock) return false;
        IOLockLock(fBlLock);
        const phx::backlight::Request r = fBlPower.userSet(level);
        const bool ok = applyBacklightLocked(r);
        const phx::backlight::Diag d = snapshotBacklightLocked();
        IOLockUnlock(fBlLock);
        publishBacklightDiag(d);
        return ok;
    }
    // Controller enable / mode-set / display rebind: re-program the saved user target. Returns the persistent
    // target so the parameter handler can publish it even when a transient dim last moved the active level.
    uint32_t backlightRestoreUser(const char *why) {
        // -phxbloff and "PWM not running" leave no handler: never write the panel in that state.
        if (!fBlLock || !fBacklight) return fBlPower.userBrightness();
        IOLockLock(fBlLock);
        const phx::backlight::Request r = fBlPower.restore();
        (void)applyBacklightLocked(r);
        const phx::backlight::Diag d = snapshotBacklightLocked();
        IOLockUnlock(fBlLock);
        publishBacklightDiag(d);
        PFBLOG("backlight: restore on %s, user %u active %u", why ? why : "?", d.userBrightness, d.activeBrightness);
        return d.userBrightness;
    }
    uint32_t backlightUserLevel() const { return fBlPower.userBrightness(); }
    void displayPower(bool on) {
        // The display state is recorded even when there is no backlight to drive: the frame path classifies a dark
        // panel under its own counter instead of reporting an unsupported frame or a latch timeout.
        // Called with fZcLock held: use the already-owned cursor/HOME entries and never
        // re-lock the non-recursive domain.
        fDisplayAsleep = !on;
        // Sleep and wake are both power transitions.  The exported disable
        // proof belongs to the gate-off period before this transition, and
        // Phase 3 verifies with the gate off, so revoke it unconditionally:
        // a proof that straddles sleep/wake (or a repeated/cancelled wake)
        // must never answer the copy window.  This touches only the proof;
        // arming, leases and scanout are unchanged.  The caller holds
        // fZcLock, so use the already-owned invalidation entry.
        zcNotePowerTransitionLocked();
        if (!on) {
            // Keep the converted image cached across the transition; only hide the cursor. Wake
            // then reprograms from the same image instead of dropping it until WindowServer
            // happens to resend one, and the OS's next setCursorState re-shows it.
            fCurVisible = false;
            curDisableOwned();
            (void)zcHomeLocked(true, phx::dcnzc::kHomeReasonSleep);
        }
        if (!fBacklight || !fBlLock) return;
        IOLockLock(fBlLock);
        if (on == fBlPower.powered()) { IOLockUnlock(fBlLock); return; }   // idempotent on/off
        const phx::backlight::Request r = fBlPower.power(on);
        (void)applyBacklightLocked(r);
        const phx::backlight::Diag d = snapshotBacklightLocked();
        IOLockUnlock(fBlLock);
        fBacklight->setProperty("PhxDark", !on);
        publishBacklightDiag(d);
        PFBLOG("backlight: display power %s, user %u active %u restores %u",
               on ? "on" : "off", d.userBrightness, d.activeBrightness, d.restoreCount);
    }
    bool backlightDark() const { return !fBlPower.powered(); }
    bool displayAsleep() const { return fDisplayAsleep; }
    // which calls reach the panel, newest first, as the registry property PhxTrace (the brightness slider moved and no
    // brightness parameter arrived, 2026-10-25); the log does not reach the unified log
    char fTrace[16][48] = {}; unsigned fTraceN = 0;
    void trace(const char *what, uint32_t a, uint64_t v) {
        char line[48]; snprintf(line, sizeof line, "%s %c%c%c%c=0x%llx", what, (char)(a >> 24), (char)(a >> 16), (char)(a >> 8), (char)a,
                                (unsigned long long)v);
        if (fTraceN && !strcmp(line, fTrace[(fTraceN - 1) % 16])) return;   // repeats of the last call
        strlcpy(fTrace[fTraceN++ % 16], line, sizeof fTrace[0]);
        char all[16 * 48 + 16] = ""; for (unsigned i = 0; i < 16 && i < fTraceN; i++) { strlcat(all, fTrace[(fTraceN - 1 - i) % 16], sizeof all); strlcat(all, "; ", sizeof all); }
        setProperty("PhxTrace", all);
    }
    // the built-in panel is a TFT: AppleBacklightDisplay then drives it (brightness, dimming), as on a MacBook
    IOReturn getAppleSense(IOIndex idx, UInt32 *senseType, UInt32 *primary, UInt32 *extended, UInt32 *displayType) override {
        if (idx != 0 || !fBacklight) return kIOReturnUnsupported;
        if (senseType) *senseType = 0;
        if (primary) *primary = 0;
        if (extended) *extended = 0;
        if (displayType) *displayType = 2;   // kPanelTFTConnect (IOMacOSVideo.h, the NDRV headers)
        return kIOReturnSuccess;
    }
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    // Close the gate and prove HOME in one fZcLock interval.  The gate store is
    // inside the same critical section as the HOME attempt (and the request is
    // opened before the store), so an ordinary copy that observes 0 blocks on
    // fZcLock until this request has published its own proof; it can never run
    // the actual return first and leave this call looking unarmed.  A queued
    // retry after the unlock still clears gIopFlipped, but it cannot touch the
    // explicit request's evidence.
    IOReturn zcDisableRequest() {
        if (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) {
            // stop() owns the final publication.  A sysctl writer that raced
            // the instance teardown must not open a request after it.
            __atomic_store_n(&gPhxZeroCopy, 0, __ATOMIC_RELEASE);
            return kIOReturnNotReady;
        }
        if (!fZcLock) {
            __atomic_store_n(&gPhxZeroCopy, 0, __ATOMIC_RELEASE);
            return kIOReturnNotReady;
        }
        IOLockLock(fZcLock);
        if (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) {
            __atomic_store_n(&gPhxZeroCopy, 0, __ATOMIC_RELEASE);
            IOLockUnlock(fZcLock);
            return kIOReturnNotReady;
        }
        const bool gateWasOff = __atomic_load_n(&gPhxZeroCopy, __ATOMIC_ACQUIRE) == 0;
        if (!gateWasOff) {
            // A new armed period starts here; no earlier generation's retained
            // HOME may answer this request.
            fZcRetainedHomeAddr = 0;
            fZcRetainedHomeFmt = 0;
        }
        const int64_t request = fZcHomeCoordinator.beginDisableRequest(gateWasOff);
        zcPublishHomeRequest(fZcHomeCoordinator.request());
        __atomic_store_n(&gPhxZeroCopy, 0, __ATOMIC_RELEASE);
        // The #29 scaled session (a bound lease or a live scanout) does NOT arm #30's gate, so
        // zcHomeLocked() alone would leave it scanning and holding its lease after an explicit
        // disable. Take it HOME first: end() releases the lease only on a confirmed HOME.
        if (fHiDpi.boundLease() || fScanout.armed()) (void)fHiDpi.end();
        const IOReturn result = zcHomeLocked(true, phx::dcnzc::kHomeReasonDisable, request);
        IOLockUnlock(fZcLock);
        return result;
    }

    // Re-enable and stale-proof invalidation.  The generation advances so a
    // queued call from the old gate-off period cannot complete a new request.
    void zcEnableZeroCopy() {
        if (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) return;
        if (!fZcLock) {
            __atomic_store_n(&gPhxZeroCopy, 1, __ATOMIC_RELEASE);
            phx::dcnzc::HomeRequestSnapshot invalid{};
            invalid.state = phx::dcnzc::kHomeRequestNone;
            invalid.snapshot.vmid = UINT32_MAX;
            zcPublishHomeRequest(invalid);
            return;
        }
        IOLockLock(fZcLock);
        if (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) {
            // Do not re-enable or republish while the instance is going away;
            // stop() already published the final "none".
            IOLockUnlock(fZcLock);
            return;
        }
        fZcHomeCoordinator.invalidate();
        fZcRetainedHomeAddr = 0;
        fZcRetainedHomeFmt = 0;
        __atomic_store_n(&gPhxZeroCopy, 1, __ATOMIC_RELEASE);
        zcPublishHomeRequest(fZcHomeCoordinator.request());
        IOLockUnlock(fZcLock);
    }

    // Revoke the exported disable proof.  The caller holds fZcLock: the
    // generation bump, the retained-HOME clear and its publication belong to
    // the same critical section as the transition that follows them.  Taking
    // the non-recursive domain again here would deadlock first-boot
    // setPowerState(1) on every power entry that already owns it.
    void zcInvalidateDisableProofLocked() {
        fZcHomeCoordinator.invalidate();
        fZcRetainedHomeAddr = 0;
        fZcRetainedHomeFmt = 0;
        zcPublishHomeRequest(fZcHomeCoordinator.request());
    }

    void zcInvalidateDisableProof() {
        if (!fZcLock) {
            phx::dcnzc::HomeRequestSnapshot invalid{};
            invalid.state = phx::dcnzc::kHomeRequestNone;
            invalid.snapshot.vmid = UINT32_MAX;
            zcPublishHomeRequest(invalid);
            return;
        }
        IOLockLock(fZcLock);
        zcInvalidateDisableProofLocked();
        IOLockUnlock(fZcLock);
    }

    // Any actual display/system power transition revokes the exported disable
    // proof, whether the zero-copy gate is on or off.  Phase 3 verifies with
    // the gate off, so an old terminal result must not survive sleep/wake (or
    // a repeated/cancelled wake) through the copy window.  This advances the
    // gate-off generation and clears the retained HOME address, but leaves
    // arming, leases and scanout untouched.  Callers (displayPower,
    // setPowerState) already hold fZcLock, so this must not re-lock it.
    void zcNotePowerTransitionLocked() { zcInvalidateDisableProofLocked(); }

    IOReturn zcDisableImmediate() { return zcDisableRequest(); }
    // Runtime gate (debug.phxfb_hwcursor). Off: clear the DCN enable bits but retain the cached image,
    // so a subsequent enable restores the cursor immediately instead of waiting for WindowServer to
    // resend it. On: reprogram now when the frame path can fetch the cursor; otherwise the next
    // image/state update arms it. The caller has already stored the new gate value.
    void hwCursorGateSet(bool enable) {
        if (!fZcLock) return;
        CursorDiagSnapshot snap;
        IOLockLock(fZcLock);
        switch (phx::dcncur::cursorToggleAction(enable, cursorEligibility(enable))) {
        case phx::dcncur::CursorAction::kProgram: curProgramLocked(); break;
        case phx::dcncur::CursorAction::kDisable: curDisableLocked(); break;
        case phx::dcncur::CursorAction::kNone: break;
        }
        snap = snapshotCursorDiagLocked();
        IOLockUnlock(fZcLock);
        publishCursorDiag(snap);
    }
    IOReturn enableController() override {
        // Item #81: a controller (re)enable is a good late point to resolve the panel size
        // after IODisplay has published its EDID.
        refreshPanelSizeFromEdid();
        // Item #38: a controller (re)enable is a rebind of the panel's user brightness.
        (void)backlightRestoreUser("enable-controller");
        return kIOReturnSuccess;
    }
    // Called by the backlight parameter handler when IODisplay binds the panel (often after
    // IOFramebuffer::start() already built IOFBConfig). Resolve the size from the display's
    // EDID and ask CoreDisplay to re-sense if this transitions 0x0 -> a complete size.
    void onDisplayAttached(IODisplay *display) {
        if (!display) return;
        refreshPanelSizeFromEdid(display);
    }
    bool isConsoleDevice() override { return !fBeside; }
    uint64_t rasterApertureBytes() const { return (uint64_t)fRowBytes * fHeight; }
    uint64_t currentBackingBytes() const {
        const phx::hidpi::ModeEntry *e = fModes.count ? &fModes.mode[fModes.current] : nullptr;
        return e ? phx::hidpi::mulSat(e->pitch, e->backingH) : rasterApertureBytes();
    }
    bool scaledApertureArmed() const { return fHiDpiTrial && kDcnScalerPathVerified && fHiDpi.ready(); }
    // Recompute the aperture for the mode on the head. Called under fZcLock on a modeset and at
    // start(); the IOGraphics setup thread reads it through getApertureRange/getVRAMRange right
    // after the mode change that produced it.
    void updateAperture() {
        const phx::hidpi::ApertureSpan s = phx::hidpi::apertureSpan(
            rasterApertureBytes(), currentBackingBytes(), scaledApertureArmed(), fConsoleBarBytes);
        const bool changed = s.offset != fApertureOffset || s.bytes != fApertureBytes ||
                             s.scaled != fApertureScaled;
        fApertureOffset = s.offset; fApertureBytes = s.bytes; fApertureScaled = s.scaled;
        const phx::hidpi::ModeEntry *e = fModes.count ? &fModes.mode[fModes.current] : nullptr;
        if (changed) {
            PFBLOG("aperture: offset 0x%llx bytes %llu%s%s (mode 0x%x backing %ux%u raster %ux%u, BAR %llu)",
                   (unsigned long long)fApertureOffset, (unsigned long long)fApertureBytes,
                   fApertureScaled ? " scaled-slice" : "", s.refused ? " refused->raster" : "",
                   e ? (unsigned)e->id : 0u, e ? e->backingW : 0u, e ? e->backingH : 0u,
                   fWidth, fHeight, (unsigned long long)fConsoleBarBytes);
        }
        setProperty("PhxFBApertureOffset", (unsigned long long)fApertureOffset, 64);
        setProperty("PhxFBApertureBytes", (unsigned long long)fApertureBytes, 64);
        setProperty("PhxFBApertureScaled", (unsigned long long)(fApertureScaled ? 1u : 0u), 32);
    }
    IODeviceMemory *getApertureRange(IOPixelAperture aperture) override {
        if (aperture != kIOFBSystemAperture) return nullptr;
        const uint64_t bytes = fApertureBytes ? fApertureBytes : rasterApertureBytes();
        const IOPhysicalAddress phys = fBase + (IOPhysicalAddress)fApertureOffset;
        if (!bytes || phys < fBase) return nullptr;
        return IODeviceMemory::withRange(phys, (IOPhysicalLength)bytes);
    }
    IODeviceMemory *getVRAMRange() override { return getApertureRange(kIOFBSystemAperture); }
    const char *getPixelFormats() override {
        // Gate off (or a stream that is not already 10bpc) is the exact origin/main answer.
        return tenBitEligible() ? (IO32BitDirectPixels "\0" kIO30BitDirectPixels "\0")
                                : (IO32BitDirectPixels "\0");
    }
    void publishCurrentMode() {
        const phx::hidpi::ModeEntry *e = fModes.count ? &fModes.mode[fModes.current] : nullptr;
        updateAperture();
        // Layer 3: the bound WindowServer's next present may wait for an asynchronous flip. One
        // refresh period and a quarter: a flip in flight lands at the next vblank, so a longer
        // wait would only hold the compositor's thread (the frame is dropped instead). Republished
        // from the measured mode so a 60 Hz fallback never inherits a 120 Hz bound.
        {
            const uint64_t frameUs = fFrameNs / 1000;
            setProperty("NVRMFlipWaitUs", (unsigned long long)(frameUs + frameUs / 4), 64);
        }
        // The one scaled geometry the DCN transaction has a generated plan for. Only this mode may
        // advertise its backing through AGDC; every other scaled candidate stays on the
        // compositor path (PhxAGDC reads this property on each 0x921/0x711 query).
        const bool verifiedScaled = e && e->scaled && scaledApertureArmed() &&
            e->backingW == fModeLimits.provenScaledW && e->backingH == fModeLimits.provenScaledH;
        setProperty("PhxFBModeScaledVerified", (unsigned long long)(verifiedScaled ? 1u : 0u), 32);
        setProperty("PhxFBModeCurrent", (unsigned long long)(e ? (unsigned)e->id : 0u), 32);
        setProperty("PhxFBModeBackingWidth", (unsigned long long)(e ? e->backingW : 0u), 32);
        setProperty("PhxFBModeBackingHeight", (unsigned long long)(e ? e->backingH : 0u), 32);
        setProperty("PhxFBModeRasterWidth", (unsigned long long)(e ? e->rasterW : 0u), 32);
        setProperty("PhxFBModeRasterHeight", (unsigned long long)(e ? e->rasterH : 0u), 32);
        setProperty("PhxFBModePitch", (unsigned long long)(e ? e->pitch : 0u), 32);
        // Active panel timing for PhxAGDC (0x921/0x711 reads these on every query) and for
        // live acceptance after a DRR refresh switch.
        setProperty("PhxFBRefreshMilliHz", fRefreshMilliHz, 32);
        if (fHTotal) setProperty("PhxFBHTotal", fHTotal, 32);
        if (fVTotal) setProperty("PhxFBVTotal", fVTotal, 32);
    }

    void ensureModes() {
        if (fModesReady) return;
        // fPanelMeasured stays false, so this rebuilds on every query. build() resets the set to
        // its startup default, which used to lose the selected mode: getCurrentDisplayMode()
        // then answered 0x2 (the exact-2x default) after a switch to 0x1 or 0x100, and
        // setDisplayMode() captured that stale index as `priorMode` (CoreDisplay's
        // "ioModeIDreadback 0x2" and its post-wake forced modeset). Carry the selection over
        // by mode id; the first build keeps build()'s own startup choice.
        const int32_t priorCurrent = fModes.count && fModes.current < fModes.count ? fModes.mode[fModes.current].id : 0;
        const int32_t priorStartup = fModes.count && fModes.startup < fModes.count ? fModes.mode[fModes.startup].id : 0;
        const uint32_t panelRefresh = fNativeRefreshMilliHz ? fNativeRefreshMilliHz : fRefreshMilliHz;
        const uint32_t panelHTotal = fNativeHTotal ? fNativeHTotal : fPanelTiming.hTotal;
        const uint32_t panelVTotal = fNativeVTotal ? fNativeVTotal : fPanelTiming.vTotal;
        fPanelInfo = phx::hidpi::PanelInfo{};
        fPanelInfo.rasterW = fWidth; fPanelInfo.rasterH = fHeight;
        fPanelInfo.rowBytes = fRowBytes;
        fPanelInfo.refreshMilliHz = panelRefresh;
        fPanelInfo.pixelClock = fPanelTimingValid ? fPanelTiming.pixelClock : 0;
        fPanelInfo.detailedTiming = fPanelTimingValid;
        {
            // The plan boundary: only the panel's own timing may reach the transaction.
            phx::hidpi::scanout::PanelGeometry g;
            if (fPanelTimingValid) {
                g.rasterW = fWidth; g.rasterH = fHeight; g.rowBytes = fRowBytes;
                g.hTotal = fPanelTiming.hTotal; g.vTotal = panelVTotal;
                g.pixelClockHz = fPanelTiming.pixelClock;
                // The DCHUB reference the timer actually runs at; unreadable keeps 24 MHz,
                // and the transaction refuses any clock it has no generated plan for.
                g.refKhz = 24000;
                if (fMmio && fMmio->getLength() >= (phx::hidpi::scanout::kRegDchubbubGlobalTimerCntl + 1) * 4) {
                    const volatile uint32_t *r = (const volatile uint32_t *)fMmio->getVirtualAddress();
                    g.refKhz = phx::hidpi::scanout::refKhzFromTimer(r[phx::hidpi::scanout::kRegDchubbubGlobalTimerCntl]);
                }
            }
            fScanout.setPanel(g);
            fScanout.setScalerVerified(kDcnScalerPathVerified);
            // The DPPCLK gate Session::execute applies is fed by the live DCCG block, not a
            // default. Read it now (and publish what it says) so a scaled mode cannot be
            // published against an unmeasured clock; hiDpiPower/hiDpiHandoff refresh it later.
            if (fMmio) (void)syncHardwareDppClock(true);
        }
        // The trial's wiring: the adapter gets the transaction and a monotonic clock. The
        // page-table buffer and the lease-release hook are installed in start(), before the
        // handoff can ever be called (a call before then finds the adapter not ready and
        // refuses, so no register is touched).
        fHiDpi.wire(&fScanout, &PhxAMDFB::hiDpiClock);
        fPanelInfo.hTotal = fPanelTimingValid ? fPanelTiming.hTotal : panelHTotal;
        fPanelInfo.vTotal = fPanelTimingValid ? panelVTotal : (panelVTotal ? panelVTotal : fVTotal);
        uint32_t altVTotal = 0;
        const bool drrEnabled = drrGate() && drrAltVTotal(altVTotal);
        fPanelInfo.refreshOptionCount = 0;
        if (drrEnabled) {
            fPanelInfo.refreshOptions[0].refreshMilliHz = phx::drr::kSecondaryRefreshMilliHz;
            fPanelInfo.refreshOptions[0].vTotal = altVTotal;
            fPanelInfo.refreshOptionCount = 1;
        }
        if (fPanelTimingValid) {
            fPanelInfo.hSyncOffset = fPanelTiming.hSyncOffset; fPanelInfo.hSyncWidth = fPanelTiming.hSyncWidth;
            fPanelInfo.vSyncOffset = fPanelTiming.vSyncOffset; fPanelInfo.vSyncWidth = fPanelTiming.vSyncWidth;
            fPanelInfo.hPositive = fPanelTiming.hPositive; fPanelInfo.vPositive = fPanelTiming.vPositive;
        }
        fModeLimits = phx::hidpi::Limits{};
        fModeLimits.maxDimension = phx::hidpi::kMaxDimension;
        fModeLimits.maxPitchBytes = phx::hidpi::kMaxDimension * 4u;
        fModeLimits.maxBackingBytes = kVramCap;   // the accelerator's VRAM budget bounds a backing surface
        // A scaled mode may be registered only when the whole path can present it: a verified
        // DSCL transaction, an attached zero-copy producer, and the operator's trial opt-in.
        fModeLimits.scalerAvailable = kDcnScalerPathVerified && fHiDpi.ready() && fHiDpiTrial;
        // The only scaled geometry the DCN plan is verified for (#30's backing). Detailed
        // timings for any other scaled size are refused by validateTiming, so the OS keeps
        // compositor scaling for modes 0x101..0x103 instead of handing the display pipe a
        // surface neither the #29 transaction nor the #30 handoff can scan.
        if (kDcnScalerPathVerified) {
            fModeLimits.provenScaledW = phx::dcnzc::kHidpiBackingW;
            fModeLimits.provenScaledH = phx::dcnzc::kHidpiBackingH;
        }
        if (phx::hidpi::build(fPanelInfo, fModeLimits, fHiRes, drrEnabled, fModes)) {
            PFBLOG("hidpi: %u mode(s)%s, %u candidate(s) refused (last reason %d), scaler %s, DRR %s",
                   fModes.count, fHiRes ? " (HiDPI opt-in)" : "", fModes.refused, (int)fModes.lastRefusal,
                   fModeLimits.scalerAvailable ? "available" : "not programmed",
                   drrEnabled ? "on" : "off");
            for (uint32_t i = 0; i < fModes.count; ++i)
                PFBLOG("hidpi: mode 0x%x backing %ux%u raster %ux%u pitch %u%s%s%s refresh %u mHz vTotal %u",
                       fModes.mode[i].id, fModes.mode[i].backingW, fModes.mode[i].backingH,
                       fModes.mode[i].rasterW, fModes.mode[i].rasterH, fModes.mode[i].pitch,
                       fModes.mode[i].hiRes ? " HiRes" : "", fModes.mode[i].scaled ? " scaled" : "",
                       fModes.mode[i].id & phx::hidpi::kSecondaryRefreshIdFlag ? " 60Hz" : "",
                       fModes.mode[i].refreshMilliHz, fModes.mode[i].vTotal);
        } else {
            // Deterministic fallback: the native raster only, with the opt-in HiRes flag intact.
            fModes = phx::hidpi::ModeSet{};
            phx::hidpi::ModeEntry &m = fModes.mode[0];
            m.id = phx::hidpi::kNativeModeId;
            m.backingW = m.rasterW = fWidth; m.backingH = m.rasterH = fHeight;
            m.pitch = fRowBytes; m.native = m.preferred = true; m.presentable = true;
            m.hiRes = fHiRes;
            if (drrEnabled) { m.refreshMilliHz = panelRefresh; m.vTotal = panelVTotal; }
            fModes.count = 1;
            PFBLOG("hidpi: no validated mode set (raster %ux%u row %u); native fallback only", fWidth, fHeight, fRowBytes);
        }
        // Re-select the mode that was current before this rebuild, when the new set still
        // offers it; an unavailable id falls back to build()'s startup default.
        if (priorCurrent) {
            const int index = phx::hidpi::indexOf(fModes, priorCurrent);
            if (index >= 0) fModes.current = static_cast<uint32_t>(index);
        }
        if (priorStartup) {
            const int index = phx::hidpi::indexOf(fModes, priorStartup);
            if (index >= 0) fModes.startup = static_cast<uint32_t>(index);
        }
        fModesReady = fPanelMeasured;   // a pre-measure set is rebuilt once the panel is measured
    }

    // ---- Item #47: opt-in 30-bit SDR ------------------------------------------------
private:
    bool tenBitGate() const { return __atomic_load_n(&gPhx10Bit, __ATOMIC_ACQUIRE) != 0; }

    // The live stream encoder is the authority. It was trained by the GOP before macOS took
    // over, so "already 10bpc RGB with the stream enabled" is direct evidence that the link
    // carries 10bpc at this timing; it needs no DPCD/AUX transaction and no register write.
    bool tenBitStreamVerified() const {
        using namespace phx::dc314;
        if (!fMmio || fMmio->getLength() < phx::dcnzc::kMinMmioBytes) return false;
        const volatile uint32_t *regs = zcRegs();
        if (!regs) return false;
        const uint32_t pf = regs[kRegDp0PixelFormat];
        const uint32_t msa = regs[kRegDp0MsaColorimetry];
        const uint32_t vs = regs[kRegDp0VidStreamCntl];
        if (pf == UINT32_MAX || msa == UINT32_MAX || vs == UINT32_MAX) return false;
        return dpComponentDepthIsTenBit(pf) && dpEncodingIsRgb(pf) &&
               msaMisc0IsTenBit(msa) && dpStreamEnabled(vs);
    }

    // Offering depth 1 is always conditional: the panel timing must be validated and the live
    // encoder must already be at 10bpc. getPixelInformation re-checks it, so a stream that
    // changed underneath us can never be advertised as 30-bit.
    bool tenBitEligible() const {
        return tenBitGate() && fPanelTimingValid && fWidth && fHeight && tenBitStreamVerified();
    }

    void publishGamma(bool tenBit) {
        setProperty("IOFBGammaWidth", tenBit ? 10ull : 8ull, 32);
        setProperty("IOFBGammaCount", 256ull, 32);
        setProperty("DisplayGammaChannels", 3ull, 32);
        setProperty("DisplayGammaEntryCount", 256ull, 32);
        setProperty("DisplayGammaEntrySize", tenBit ? 2ull : 1ull, 32);
    }

    // Called under fZcLock. The DP stream is verified, not written; FMT/DCCG and (when no
    // zero-copy frame owns them) HUBP/CNVC are written, and the exact prior values are kept
    // for tenBitRestoreLocked().
    bool tenBitApplyLocked() {
        using namespace phx::dc314;
        const auto read = [this](uint32_t reg) { return zcRead(reg); };
        const DeepColorState snap = captureState(read);
        ApplyPlan plan{};
        const uint32_t why = planTenBit(snap, 10, plan, !fZcArmed);
        if (why != kOk) { fTenBitRefusal = why; return false; }
        const auto write = [this](uint32_t reg, uint32_t value) { return zcWrite(reg, value); };
        if (!applyPlan(plan, write) || !stateMatchesPlan(snap, plan, read, !fZcArmed)) {
            fTenBitRefusal = kUnreadable;
            (void)restoreState(snap, write, !fZcArmed);
            return false;
        }
        fTenBitSnap = snap;
        fTenBitApplied = true;
        fTenBitRefusal = kOk;
        // A zero-copy frame owns HUBP/CNVC until its latch/HOME. The next HOME must restore the
        // depth this framebuffer now advertises, so carry it in the captured home format; the
        // flip that returns to HOME programs the format itself.
        if (fZcArmed) {
            fZcOrigSurfCfg = withField(fZcOrigSurfCfg, kSurfaceFormatMask, 0,
                                       kDcnFormatArgb2101010);
            fZcOrigCnvcFmt = withField(fZcOrigCnvcFmt, kSurfaceFormatMask, 0,
                                       kDcnFormatArgb2101010);
        }
        publishGamma(true);
        return true;
    }

    // Called under fZcLock. Restores the four written registers bit-for-bit. The surface
    // format is skipped while a zero-copy frame owns it; the next flip programs 8-bit again.
    bool tenBitRestoreLocked() {
        using namespace phx::dc314;
        if (!fTenBitApplied) { publishGamma(false); return true; }
        const auto write = [this](uint32_t reg, uint32_t value) { return zcWrite(reg, value); };
        const bool ok = restoreState(fTenBitSnap, write, !fZcArmed);
        if (fZcArmed) {
            const uint32_t homeFmt = fTenBitSnap.hubpSurfaceConfig & kSurfaceFormatMask;
            const uint32_t homeCnvc = fTenBitSnap.cnvcSurfacePixelFormat & kSurfaceFormatMask;
            fZcOrigSurfCfg = withField(fZcOrigSurfCfg, kSurfaceFormatMask, 0, homeFmt);
            fZcOrigCnvcFmt = withField(fZcOrigCnvcFmt, kSurfaceFormatMask, 0, homeCnvc);
        }
        fTenBitApplied = false;
        fTenBitRefusal = kOk;
        publishGamma(false);
        return ok;
    }

    // Called under fZcLock. Cache the eight registers that decide the stream so the sysctl
    // thread can publish them without touching MMIO (stop() may free fMmio concurrently).
    void captureTenBitDcnLocked() {
        using namespace phx::dc314;
        const auto read = [this](uint32_t reg) { return zcRead(reg); };
        const DeepColorState snap = captureState(read);
        fDcnHubpFmt = snap.hubpSurfaceConfig;
        fDcnCnvcFmt = snap.cnvcSurfacePixelFormat;
        fDcnFmtCtl = snap.fmtBitDepthControl;
        fDcnDpPixFmt = snap.dpPixelFormat;
        fDcnDpMsa = snap.dpMsaColorimetry;
        fDcnDpVidStream = snap.dpVidStreamCntl;
        fDcnPixclkResync = snap.pixclkResync;
        fDcnDpLink = snap.dpLinkCntl;
        fDcnSnapValid = snap.valid;
    }

    // Called under fZcLock from a flip or scaled-handoff path after HUBP0/CNVC were programmed.
    // Keeping the two cached scalars current is two stores; the allocation-bearing IORegistry
    // republish happens only when a format actually changed, so a steady 120 Hz stream pays a
    // compare and never a property write. Context: zcFlipTo()/hiDpiHandoff() run on the display
    // pipe's transaction thread (not an interrupt or spin context) and already call
    // setProperty() for their own counters, so publishing here is safe.
    void noteProgrammedSurfaceFormatLocked(uint32_t surfCfg, uint32_t cnvcFmt) {
        const uint32_t priorHubp = fDcnHubpFmt;
        const uint32_t priorCnvc = fDcnCnvcFmt;
        fDcnHubpFmt = surfCfg;
        fDcnCnvcFmt = cnvcFmt;
        if (surfCfg != priorHubp || cnvcFmt != priorCnvc) publishTenBitState();
    }

    // Runs on fVblWorkLoop, never under fZcLock. Firing the connect interrupt is what makes
    // WindowServer/CoreDisplay re-sense the display and re-read getPixelFormats() and
    // maxDepthIndex; the dimension-change notification is what IODisplay watches for a mode
    // re-enumeration. Because no framebuffer lock is held here, a callback that synchronously
    // re-enters setDisplayMode()/getPixelInformation() cannot deadlock on fZcLock.
    static IOReturn tenBitNotifyThunk(OSObject *owner, void *, void *, void *, void *) {
        ((PhxAMDFB *)owner)->deliverTenBitRefresh();
        return kIOReturnSuccess;
    }
    void deliverTenBitRefresh() {
        if (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) return;
        // Publish target/ref before the release-store of proc in registerForInterruptType();
        // loading proc with acquire here gives a consistent triple.
        IOFBInterruptProc proc = __atomic_load_n(&fConnect.proc, __ATOMIC_ACQUIRE);
        OSObject *target = fConnect.target;
        void *ref = fConnect.ref;
        if (proc) proc(target, ref);
        (void)deliverFramebufferNotification(kIOFBNotifyDisplayDimsChange);
        const uint32_t count = __atomic_add_fetch(&gPhx10BitNotifyCount, 1, __ATOMIC_RELEASE);
        setProperty("PhxFB10BitNotifyCount", (unsigned long long)count, 32);
        PFBLOG("debug.phxfb_10bit: depth-table refresh delivered (count %u)", count);
    }
    // Deferred off the sysctl thread onto the framebuffer's own workloop. runAction is called
    // with no fZcLock held; it sleeps only until the workloop gate opens for a client action.
    void scheduleTenBitNotify() {
        if (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) || !fVblWorkLoop) return;
        const IOReturn rc = fVblWorkLoop->runAction(tenBitNotifyThunk, this, nullptr, nullptr, nullptr, nullptr);
        if (rc != kIOReturnSuccess) PFBLOG("debug.phxfb_10bit: refresh notification not scheduled (%d)", rc);
    }

    // Item #81: the same connect + display-dims refresh mechanism, on the framebuffer's own
    // workloop and never under fZcLock. Used for a late panel-size attach and for a mode-table
    // refresh after debug.phxfb_drr is toggled.
    void deliverConnectDimsChange() {
        IOFBInterruptProc proc = __atomic_load_n(&fConnect.proc, __ATOMIC_ACQUIRE);
        OSObject *target = fConnect.target;
        void *ref = fConnect.ref;
        if (proc) proc(target, ref);
        (void)deliverFramebufferNotification(kIOFBNotifyDisplayDimsChange);
    }
    static IOReturn panelSizeNotifyThunk(OSObject *owner, void *, void *, void *, void *) {
        ((PhxAMDFB *)owner)->deliverPanelSizeRefresh();
        return kIOReturnSuccess;
    }
    void deliverPanelSizeRefresh() {
        if (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) return;
        deliverConnectDimsChange();
        const uint32_t count = __atomic_add_fetch(&gPhxPanelSizeNotifyCount, 1, __ATOMIC_RELEASE);
        setProperty("PhxFBPanelSizeNotifyCount", (unsigned long long)count, 32);
        PFBLOG("panel-size refresh delivered (count %u)", count);
    }
    void schedulePanelSizeNotify() {
        if (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) || !fVblWorkLoop) return;
        const IOReturn rc = fVblWorkLoop->runAction(panelSizeNotifyThunk, this, nullptr, nullptr, nullptr, nullptr);
        if (rc != kIOReturnSuccess) PFBLOG("panel-size refresh notification not scheduled (%d)", rc);
    }
    void maybeSchedulePanelSizeNotify() {
        if (!__atomic_load_n(&fPanelSizeNotifyPending, __ATOMIC_ACQUIRE)) return;
        if (!__atomic_load_n(&fStarted, __ATOMIC_ACQUIRE) || !fVblWorkLoop) return;
        __atomic_store_n(&fPanelSizeNotifyPending, false, __ATOMIC_RELEASE);
        schedulePanelSizeNotify();
    }
    static IOReturn drrNotifyThunk(OSObject *owner, void *, void *, void *, void *) {
        ((PhxAMDFB *)owner)->deliverDrrRefresh();
        return kIOReturnSuccess;
    }
    void deliverDrrRefresh() {
        if (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) return;
        deliverConnectDimsChange();
        const uint32_t count = __atomic_add_fetch(&gPhxDrrNotifyCount, 1, __ATOMIC_RELEASE);
        setProperty("PhxFBDrrNotifyCount", (unsigned long long)count, 32);
        PFBLOG("DRR mode-table refresh delivered (count %u)", count);
    }
    void scheduleDrrNotify() {
        if (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) || !fVblWorkLoop) return;
        const IOReturn rc = fVblWorkLoop->runAction(drrNotifyThunk, this, nullptr, nullptr, nullptr, nullptr);
        if (rc != kIOReturnSuccess) PFBLOG("DRR mode-table refresh notification not scheduled (%d)", rc);
    }
    void maybeScheduleDrrNotify() {
        if (!__atomic_load_n(&fDrrNotifyPending, __ATOMIC_ACQUIRE)) return;
        if (!__atomic_load_n(&fStarted, __ATOMIC_ACQUIRE) || !fVblWorkLoop) return;
        __atomic_store_n(&fDrrNotifyPending, false, __ATOMIC_RELEASE);
        scheduleDrrNotify();
    }
    // Resynchronise the VBL timer to the new frame period after a DRR switch, serialised with
    // vblFire() through the workloop gate and phase-locked to DCN OTG_STATUS_POSITION when active.
    static IOReturn vblResyncThunk(OSObject *owner, void *, void *, void *, void *) {
        PhxAMDFB *me = (PhxAMDFB *)owner;
        if (__atomic_load_n(&me->fStopping, __ATOMIC_ACQUIRE) || !me->fVblTimer) return kIOReturnSuccess;
        uint64_t d = 0;
        if (me->otgNextVblDeadline(false, d)) {
            OSAddAtomic64(1, &gVblHwLocked);
        } else {
            uint64_t period; nanoseconds_to_absolutetime(me->fFrameNs, &period);
            d = mach_absolute_time() + period;
        }
        me->fVblNext = d;
        const uint64_t now = mach_absolute_time();
        uint64_t lead; nanoseconds_to_absolutetime(1500000, &lead);
        me->fVblTimer->wakeAtTime((gVblStaged && me->fVblNext > now + lead) ? me->fVblNext - lead : me->fVblNext);
        return kIOReturnSuccess;
    }
    void scheduleVblResync() {
        if (!fVblWorkLoop) return;
        const IOReturn rc = fVblWorkLoop->runAction(vblResyncThunk, this, nullptr, nullptr, nullptr, nullptr);
        if (rc != kIOReturnSuccess) PFBLOG("DRR: VBL timer resync not scheduled (%d)", rc);
    }
    bool drrAltVTotal(uint32_t &altVTotal) const {
        altVTotal = 0;
        if (!fPanelTimingValid || !fPanelTiming.pixelClock || !fNativeHTotal || !fNativeVTotal ||
            !fNativeRefreshMilliHz || fNativeRefreshMilliHz == phx::drr::kSecondaryRefreshMilliHz)
            return false;
        uint32_t alt = 0;
        if (!phx::drr::vTotalForRefresh(fPanelTiming.pixelClock, fNativeHTotal,
                                        phx::drr::kSecondaryRefreshMilliHz, alt))
            return false;
        if (!phx::drr::vTotalValid(alt, fHeight) || alt == fNativeVTotal) return false;
        altVTotal = alt;
        return true;
    }
    bool drrSupported() const {
        uint32_t alt = 0;
        return drrAltVTotal(alt);
    }
    bool drrSecondaryActiveLocked() const {
        if (fModes.count && fModes.current < fModes.count) {
            const phx::hidpi::ModeEntry &cur = fModes.mode[fModes.current];
            if (cur.id & phx::hidpi::kSecondaryRefreshIdFlag) return true;
            if (cur.refreshMilliHz && cur.vTotal && fNativeVTotal && cur.vTotal != fNativeVTotal) return true;
        }
        return fNativeVTotal && fVTotal && fVTotal != fNativeVTotal;
    }
    void recordDrrResult(const phx::drr::Result &r) {
        __atomic_store_n(&fDrrLastStatus, (int)r.status, __ATOMIC_RELEASE);
        __atomic_store_n(&fDrrLastFrames, r.framesAdvanced, __ATOMIC_RELEASE);
        __atomic_store_n(&fDrrRollbackOk, r.rollbackOk ? 1 : 0, __ATOMIC_RELEASE);
    }
    void publishDrrState() {
        uint32_t altVTotal = 0;
        const bool supported = drrAltVTotal(altVTotal);
        const int status = __atomic_load_n(&fDrrLastStatus, __ATOMIC_ACQUIRE);
        setProperty("PhxFBDrrGate", (unsigned long long)(drrGate() ? 1u : 0u), 32);
        setProperty("PhxFBDrrSupported", (unsigned long long)(supported ? 1u : 0u), 32);
        setProperty("PhxFBDrrNativeRefreshMilliHz", fNativeRefreshMilliHz, 32);
        setProperty("PhxFBDrrNativeHTotal", fNativeHTotal, 32);
        setProperty("PhxFBDrrNativeVTotal", fNativeVTotal, 32);
        setProperty("PhxFBDrrAltVTotal", altVTotal, 32);
        setProperty("PhxFBDrrActiveRefreshMilliHz", fRefreshMilliHz, 32);
        setProperty("PhxFBDrrActiveVTotal", fVTotal, 32);
        setProperty("PhxFBDrrLastStatus", (unsigned long long)(uint32_t)status, 32);
        setProperty("PhxFBDrrLastStatusName", phx::drr::statusName((phx::drr::Status)status));
        setProperty("PhxFBDrrLastFrames", (unsigned long long)__atomic_load_n(&fDrrLastFrames, __ATOMIC_ACQUIRE), 32);
        setProperty("PhxFBDrrRollbackOk", (unsigned long long)(__atomic_load_n(&fDrrRollbackOk, __ATOMIC_ACQUIRE) ? 1u : 0u), 32);
        setProperty("PhxFBDrrNotifyCount", (unsigned long long)__atomic_load_n(&gPhxDrrNotifyCount, __ATOMIC_ACQUIRE), 32);
    }

public:
    bool tenBitActive() const {
        return __atomic_load_n(&fActiveDepth, __ATOMIC_ACQUIRE) == phx::fb10::kDepth10;
    }

    // Runtime write of debug.phxfb_10bit. Called from the sysctl thread with no framebuffer
    // lock held. Returns EBUSY when disabling while depth 1 is committed (the OS still owns a
    // 30-bit surface, so the display mode must be switched first). EBUSY, never EAGAIN: XNU's
    // sysctl_root() treats EAGAIN as its internal "retry the handler" sentinel
    // (bsd/kern/kern_sysctl.c: `if (error == EAGAIN) goto retry;`), so returning it here spins
    // __sysctl at 100% in kernel space until the display leaves depth 1. Every SYSCTL_PROC
    // handler in this file must stay clear of EAGAIN for the same reason. On success the gate
    // is stored, eligibility is re-evaluated, and the depth-table refresh is edge-triggered
    // only when tenBitEligible() actually changed sign.
    int tenBitGateSet(bool enable) {
        if (!enable && tenBitActive()) {
            PFBLOG("debug.phxfb_10bit=0 refused: depth 1 is active; switch the display mode first");
            return EBUSY;
        }
        const bool wasEligible = tenBitEligible();
        __atomic_store_n(&gPhx10Bit, enable ? 1 : 0, __ATOMIC_RELEASE);
        __atomic_store_n(&gPhx10BitSource, (int)phx::fb10::kGateSysctl, __ATOMIC_RELEASE);
        const bool nowEligible = tenBitEligible();
        publishTenBitState();
        const bool started = __atomic_load_n(&fStarted, __ATOMIC_ACQUIRE);
        if (phx::fb10::transitionNeedsNotify(started, wasEligible, nowEligible))
            scheduleTenBitNotify();
        return 0;
    }

    bool drrGate() const { return __atomic_load_n(&gPhxDrr, __ATOMIC_ACQUIRE) != 0; }

    // Runtime write of debug.phxfb_drr. Called from the sysctl thread with no framebuffer lock
    // held. Returns EBUSY (never EAGAIN) when enabling on unsupported timing, or when disabling
    // while a secondary-refresh mode is on the head (switch to the native refresh first).
    int drrGateSet(bool enable) {
        const bool was = drrGate();
        bool refuse = false;
        const char *reason = "";
        if (fZcLock) IOLockLock(fZcLock);
        if (!enable && drrSecondaryActiveLocked()) {
            refuse = true;
            reason = "a secondary refresh mode is active; switch to the native refresh first";
        } else if (enable && !drrSupported()) {
            refuse = true;
            reason = "the measured panel timing has no exact 60 Hz vertical total";
        } else if (was != enable) {
            __atomic_store_n(&gPhxDrr, enable ? 1 : 0, __ATOMIC_RELEASE);
            fModesReady = false;
        }
        if (fZcLock) IOLockUnlock(fZcLock);
        if (refuse) {
            PFBLOG("debug.phxfb_drr=%d refused: %s", enable ? 1 : 0, reason);
            return EBUSY;
        }
        publishDrrState();
        if (was != enable) {
            __atomic_store_n(&fDrrNotifyPending, true, __ATOMIC_RELEASE);
            maybeScheduleDrrNotify();
        }
        PFBLOG("debug.phxfb_drr=%d -- %s", enable ? 1 : 0,
               enable ? "60 Hz mode twins offered with OTG0 DRR"
                      : "legacy single-refresh mode table");
        return 0;
    }

    uint32_t activeRefreshMilliHz() const {
        return __atomic_load_n(&fRefreshMilliHz, __ATOMIC_ACQUIRE);
    }

    // Runtime OTG0 refresh/timing re-probe (debug.phxfb_reprobe=1). Called from sysctl thread
    // with no framebuffer lock held, typically during early boot (while debug.phxfb_hold=1,
    // before WindowServer opens Head 0) right after edp0-120hz switches eDP0 from UEFI GOP
    // 60 Hz to native 120 Hz. Refuses with EBUSY (never EAGAIN) if zero-copy is armed/enabled,
    // a secondary DRR mode is active, or the panel is asleep/stopping.
    int reprobeRefresh() {
        if (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) ||
            !__atomic_load_n(&fStarted, __ATOMIC_ACQUIRE) || !fZcLock) {
            return EBUSY;
        }
        IOLockLock(fZcLock);
        const bool busy = displayAsleep() || fZcArmed ||
                          __atomic_load_n(&gPhxZeroCopy, __ATOMIC_ACQUIRE) != 0 ||
                          drrSecondaryActiveLocked();
        IOLockUnlock(fZcLock);
        if (busy) {
            PFBLOG("debug.phxfb_reprobe=1 refused: panel asleep, zero-copy active, or DRR secondary active");
            return EBUSY;
        }
        uint32_t mhz = 0, ht = 0, vt = 0;
        phx::PanelTiming pt{};
        bool ptValid = false;
        if (!probeOtg0Timing(1200, mhz, ht, vt, pt, ptValid)) {
            PFBLOG("debug.phxfb_reprobe=1 failed: OTG0 timing unreadable or out of range");
            return EIO;
        }
        IOLockLock(fZcLock);
        if (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) || displayAsleep() ||
            fZcArmed || __atomic_load_n(&gPhxZeroCopy, __ATOMIC_ACQUIRE) != 0) {
            IOLockUnlock(fZcLock);
            return EBUSY;
        }
        const uint32_t oldMhz = fRefreshMilliHz;
        __atomic_store_n(&fRefreshMilliHz, mhz, __ATOMIC_RELEASE);
        fHTotal = ht;
        fVTotal = vt;
        fNativeRefreshMilliHz = mhz;
        fNativeHTotal = ht;
        fNativeVTotal = vt;
        const uint64_t newFrameNs = 1000000000000ull / mhz;
        __atomic_store_n(&fFrameNs, newFrameNs, __ATOMIC_RELEASE);
        fPanelTiming = pt;
        fPanelTimingValid = ptValid;
        fModesReady = false;
        ensureModes();
        publishCurrentMode();
        captureTenBitDcnLocked();
        IOLockUnlock(fZcLock);

        nanoseconds_to_absolutetime(newFrameNs, &gPhxFrameAbs);
        setProperty("PhxFBDetailedTimingValid", ptValid ? kOSBooleanTrue : kOSBooleanFalse);
        if (ptValid) setProperty("PhxFBEstimatedPixelClock", pt.pixelClock, 64);
        publishTenBitState();
        publishDrrState();
        scheduleVblResync();
        scheduleDrrNotify();
        PFBLOG("reprobe: OTG0 %u -> %u mHz (%ux%u, detailed=%d, pclk=%llu)",
               oldMhz, mhz, ht, vt, ptValid ? 1 : 0, (unsigned long long)pt.pixelClock);
        return 0;
    }

    // IORegistry view: gate, live eligibility, committed depth, source, notification count,
    // the last refusal reason, and the driver's own DCN register snapshot. Safe from the sysctl
    // handler: every field is an atomic read or a cached scalar, no MMIO is touched here.
    void publishTenBitState() {
        const bool gate = tenBitGate();
        const bool eligible = tenBitEligible();
        const bool active = tenBitActive();
        setProperty("PhxFB10BitGate", (unsigned long long)(gate ? 1u : 0u), 32);
        setProperty("PhxFB10BitEligible", (unsigned long long)(eligible ? 1u : 0u), 32);
        setProperty("PhxFB30BitActive", (unsigned long long)(active ? 1u : 0u), 32);
        setProperty("PhxFB10BitRefusal", (unsigned long long)fTenBitRefusal, 32);
        const auto source = (phx::fb10::GateSource)__atomic_load_n(&gPhx10BitSource, __ATOMIC_ACQUIRE);
        setProperty("PhxFB10BitGateSource", phx::fb10::gateSourceName(source));
        setProperty("PhxFB10BitNotifyCount",
                    (unsigned long long)__atomic_load_n(&gPhx10BitNotifyCount, __ATOMIC_ACQUIRE), 32);
        // Read-only hardware proof for live acceptance, straight from the driver's own MMIO view.
        phx::dc314::DeepColorState snap{};
        snap.hubpSurfaceConfig = fDcnHubpFmt;
        snap.cnvcSurfacePixelFormat = fDcnCnvcFmt;
        snap.fmtBitDepthControl = fDcnFmtCtl;
        snap.dpPixelFormat = fDcnDpPixFmt;
        snap.dpMsaColorimetry = fDcnDpMsa;
        snap.dpVidStreamCntl = fDcnDpVidStream;
        snap.pixclkResync = fDcnPixclkResync;
        snap.dpLinkCntl = fDcnDpLink;
        snap.valid = fDcnSnapValid;
        setProperty("PhxFB10BitDcnValid", (unsigned long long)(snap.valid ? 1u : 0u), 32);
        setProperty("PhxFB10BitHubpFmt", (unsigned long long)snap.hubpSurfaceConfig, 32);
        setProperty("PhxFB10BitCnvcFmt", (unsigned long long)snap.cnvcSurfacePixelFormat, 32);
        setProperty("PhxFB10BitFmtCtl", (unsigned long long)snap.fmtBitDepthControl, 32);
        setProperty("PhxFB10BitDpPixFmt", (unsigned long long)snap.dpPixelFormat, 32);
        setProperty("PhxFB10BitDpMsa", (unsigned long long)snap.dpMsaColorimetry, 32);
        setProperty("PhxFB10BitDpVidStream", (unsigned long long)snap.dpVidStreamCntl, 32);
        setProperty("PhxFB10BitDpLink", (unsigned long long)snap.dpLinkCntl, 32);
        char snapshot[192];
        (void)phx::fb10::formatDcnSnapshot(snapshot, sizeof snapshot, snap);
        setProperty("PhxFB10BitDcnRegs", snapshot);
    }

    IOItemCount getDisplayModeCount() override { ensureModes(); return fModes.count; }

    IOReturn getDisplayModes(IODisplayModeID *modes) override {
        ensureModes();
        if (!modes) return kIOReturnBadArgument;
        for (uint32_t i = 0; i < fModes.count; ++i) modes[i] = fModes.mode[i].id;
        return kIOReturnSuccess;
    }

    IOReturn getInformationForDisplayMode(IODisplayModeID mode, IODisplayModeInformation *info) override {
        refreshPanelSizeFromEdid();
        ensureModes();
        const phx::hidpi::ModeEntry *e = phx::hidpi::find(fModes, mode);
        if (!e || !info) return kIOReturnBadArgument;
        bzero(info, sizeof(*info));
        info->maxDepthIndex = static_cast<IOIndex>(phx::fb10::maxDepthIndex(tenBitEligible()));
        // nominalWidth/Height carry the backing, as NullMoth reports horizontalScaled/horizontalActive.
        // With kDisplayModeValidForHiResFlag macOS shows the mode at density 2.0 (half the backing).
        info->nominalWidth = e->backingW; info->nominalHeight = e->backingH;
        // Physical panel size comes from the same EDID path as a444df4; dropping it made
        // System Settings lose the panel dimensions even though timing stayed correct.
        const phx::panelsize::Size size{fPanelWidthMm, fPanelHeightMm};
        phx::panelsize::fillImageDimensions(*info, size);
        const uint32_t modeRefresh = e->refreshMilliHz ? e->refreshMilliHz : fRefreshMilliHz;
        info->refreshRate = (IOFixed1616)(((uint64_t)modeRefresh << 16) / 1000);
        info->flags = kDisplayModeValidFlag | kDisplayModeSafeFlag |
                      kFramebufferSupportsGammaCorrection | kDisplayModeAcceleratorBackedFlag;
        if (e->native) info->flags |= kDisplayModeNativeFlag;
        if (e->preferred) info->flags |= kDisplayModeDefaultFlag;
        if (e->hiRes) info->flags |= kDisplayModeValidForHiResFlag;
        return kIOReturnSuccess;
    }

    UInt64 getPixelFormatsForDisplayMode(IODisplayModeID, IOIndex) override { return 0; }

    IOReturn getPixelInformation(IODisplayModeID mode, IOIndex depth, IOPixelAperture aperture, IOPixelInformation *pi) override {
        ensureModes();
        const phx::hidpi::ModeEntry *e = phx::hidpi::find(fModes, mode);
        const bool tenBit = tenBitEligible();
        if (!e || !phx::fb10::depthValid(static_cast<unsigned>(depth), tenBit) || aperture != kIOFBSystemAperture || !pi)
            return kIOReturnUnsupportedMode;
        bzero(pi, sizeof(*pi));
        const phx::fb10::PixelInfo info = phx::fb10::pixelInfoForDepth(static_cast<unsigned>(depth));
        pi->bytesPerRow = e->pitch; pi->bitsPerPixel = info.bitsPerPixel; pi->pixelType = kIORGBDirectPixels;
        pi->componentCount = info.componentCount; pi->bitsPerComponent = info.bitsPerComponent;
        for (unsigned i = 0; i < 3; ++i) pi->componentMasks[i] = info.componentMasks[i];
        strlcpy(pi->pixelFormat,
                depth == phx::fb10::kDepth10 ? kIO30BitDirectPixels : IO32BitDirectPixels,
                sizeof(pi->pixelFormat));
        pi->activeWidth = e->backingW; pi->activeHeight = e->backingH;
        return kIOReturnSuccess;
    }

    IOReturn getCurrentDisplayMode(IODisplayModeID *mode, IOIndex *depth) override {
        ensureModes();
        if (!mode || !depth || !fModes.count) return kIOReturnBadArgument;
        *mode = fModes.mode[fModes.current].id;
        *depth = __atomic_load_n(&fActiveDepth, __ATOMIC_ACQUIRE);
        return kIOReturnSuccess;
    }

    IOReturn getStartupDisplayMode(IODisplayModeID *mode, IOIndex *depth) override {
        ensureModes();
        if (!mode || !depth || !fModes.count) return kIOReturnBadArgument;
        *mode = fModes.mode[fModes.startup].id; *depth = 0;
        return kIOReturnSuccess;
    }

    IOReturn setDisplayMode(IODisplayModeID mode, IOIndex depth) override {
        ensureModes();
        // Gate off: only depth 0 exists, exactly as origin/main. Gate on: depth 1 is accepted
        // only while the live encoder verifies 10bpc (tenBitApplyLocked re-checks under fZcLock).
        if (!phx::fb10::depthValid(static_cast<unsigned>(depth), tenBitEligible())) {
            PFBLOG("setDisplayMode 0x%x: depth %u is not offered (10-bit gate %d, eligible %d)",
                   (unsigned)mode, (unsigned)depth, tenBitGate() ? 1 : 0, tenBitEligible() ? 1 : 0);
            return kIOReturnUnsupported;
        }
        // Layer 3: a mode switch reprograms the scanout the asynchronous worker also touches.
        // Hold FIRST (closing the gap where the engine is idle between frames and active() would
        // be false), then drain before taking fZcLock (the worker's zcFlip takes that lock
        // itself, so a blocking drain while holding it would deadlock). The hold stays for the
        // whole switch: a straggling worker that has not programmed yet aborts instead of
        // latching a surface against the old mode. A drain timeout demotes the gate and latches
        // fail-closed, and fZcLock still serialises whatever was already programming. Gating on
        // readiness (not activity) means an idle engine is quiesced too.
        const bool held = phxAccelIopAsyncReady();
        if (held) { phxAccelIopAsyncHoldAll(); (void)phxAccelIopAsyncDrainAll(); }
        // External IOKit entry: take the single domain unconditionally so a mode change can
        // never overlap the producer or another lifecycle caller. No shared thread-owner state.
        if (!fZcLock) { if (held) phxAccelIopAsyncResumeAll(); return kIOReturnUnsupported; }
        IOLockLock(fZcLock);
        const IOReturn rc = setDisplayModeLocked(mode, depth);
        IOLockUnlock(fZcLock);
        if (held) phxAccelIopAsyncResumeAll();
        return rc;
    }

private:
    IOReturn setDisplayModeLocked(IODisplayModeID mode, IOIndex depth) {
        phx::hidpi::Refusal why = phx::hidpi::kNone;
        const uint32_t priorMode = fModes.current;
        const IOIndex priorDepth = __atomic_load_n(&fActiveDepth, __ATOMIC_ACQUIRE);
        const bool enablingTenBit = depth == phx::fb10::kDepth10 &&
                                    priorDepth != phx::fb10::kDepth10;
        // Program the pixel-depth state before any geometry change. tenBitApplyLocked()
        // VERIFIES the live DP stream (it never rewrites an enabled link) and writes
        // FMT/DCCG plus HUBP/CNVC when no zero-copy frame owns them. A refusal leaves the
        // framebuffer at its current depth and the mode untouched.
        if (enablingTenBit && !tenBitApplyLocked()) {
            PFBLOG("setDisplayMode 0x%x: 30-bit refused (%u); depth %u stays",
                   (unsigned)mode, fTenBitRefusal, (unsigned)priorDepth);
            return kIOReturnUnsupported;
        }
        const auto undoTenBit = [&]() { if (enablingTenBit) (void)tenBitRestoreLocked(); };
        if (!phx::hidpi::select(fModes, mode, fModeLimits, why)) {
            undoTenBit();
            PFBLOG("setDisplayMode 0x%x refused (reason %d); mode 0x%x stays", (unsigned)mode, (int)why,
                   fModes.count ? (unsigned)fModes.mode[fModes.current].id : 0u);
            return kIOReturnUnsupported;
        }
        const phx::hidpi::ModeEntry &e = fModes.mode[fModes.current];
        // Item #81: a mode that names a different vertical total switches OTG0 through the DRR
        // controller while pixel clock, hTotal, active raster, sync and blanking registers stay
        // untouched. The controller pre-reads and snapshots the original registers and restores
        // them immediately on any lock/write/latch/frame-advance failure. Software state is only
        // committed after the scaled-path admission below also succeeds.
        bool drrApplied = false;
        bool drrTargetActive = false;
        phx::drr::Result drrResult{};
        const auto drrRollback = [&]() {
            if (!drrApplied) return true;
            const bool ok = phx::drr::restoreSnapshot(drrOps(), drrResult.snapshot);
            __atomic_store_n(&fDrrRollbackOk, ok ? 1 : 0, __ATOMIC_RELEASE);
            if (!ok) {
                __atomic_store_n(&fDrrLastStatus, (int)phx::drr::kRollbackFailed, __ATOMIC_RELEASE);
                PFBLOG("DRR: rollback to vTotal %u failed after a later modeset refusal",
                       drrResult.snapshot.decodedVTotal());
            }
            publishDrrState();
            if (ok) drrApplied = false;
            return ok;
        };
        if (e.refreshMilliHz && e.vTotal) {
            uint32_t expectedVTotal = 0;
            const bool targetValid = fPanelTimingValid && fPanelTiming.hTotal &&
                phx::drr::vTotalValid(e.vTotal, fHeight) &&
                phx::drr::vTotalForRefresh(fPanelTiming.pixelClock, fPanelTiming.hTotal,
                                           e.refreshMilliHz, expectedVTotal) &&
                expectedVTotal == e.vTotal;
            if (!targetValid) {
                fModes.current = priorMode;
                undoTenBit();
                drrResult.status = drrResult.failure = phx::drr::kInvalidTarget;
                drrResult.rollbackOk = true;
                recordDrrResult(drrResult);
                publishDrrState();
                PFBLOG("setDisplayMode 0x%x: invalid DRR target refresh %u mHz vTotal %u; mode 0x%x stays",
                       (unsigned)mode, e.refreshMilliHz, e.vTotal, fModes.mode[priorMode].id);
                return kIOReturnUnsupported;
            }
            drrTargetActive = true;
            if (e.vTotal != fVTotal) {
                drrResult = phx::drr::apply(drrOps(), e.vTotal, fHeight);
                recordDrrResult(drrResult);
                publishDrrState();
                if (drrResult.status != phx::drr::kOk) {
                    fModes.current = priorMode;
                    undoTenBit();
                    PFBLOG("setDisplayMode 0x%x: DRR to vTotal %u failed (%s, rollback %s, frames %u); mode 0x%x stays",
                           (unsigned)mode, e.vTotal, phx::drr::statusName(drrResult.status),
                           drrResult.rollbackOk ? "ok" : "FAILED", drrResult.framesAdvanced,
                           fModes.mode[priorMode].id);
                    return kIOReturnUnsupported;
                }
                drrApplied = true;
                PFBLOG("DRR: OTG0 vTotal %u -> %u (%u mHz), frames advanced %u",
                       fVTotal, e.vTotal, e.refreshMilliHz, drrResult.framesAdvanced);
            }
        }
        // Only THE verified DCN scaled geometry (0x100) is handled by #29's transaction. A
        // compositor-scaled mode (0x101..0x103) must end any scaled session first: leaving it
        // bound and calling requestMode with a different backing would refuse the new mode
        // instead of returning to the firmware surface.
        const bool dcnScaled = e.scaled && scaledApertureArmed() &&
            e.backingW == fModeLimits.provenScaledW && e.backingH == fModeLimits.provenScaledH;
        if (dcnScaled) {
            const phx::hidpi::present::Outcome o = fHiDpi.requestMode(e);
            if (!o.modePublishable) {
                drrRollback();
                fModes.current = priorMode;
                undoTenBit();
                PFBLOG("setDisplayMode 0x%x: scaled admission refused (%d, backing %d); mode 0x%x stays",
                       (unsigned)mode, (int)o.admission, (int)o.backingRefusal, fModes.mode[priorMode].id);
                return kIOReturnUnsupported;
            }
        } else if (fHiDpi.framePending() || fHiDpi.boundLease()) {
            const phx::hidpi::present::Outcome o = fHiDpi.end();
            if (!o.modePublishable) {
                drrRollback();
                fModes.current = priorMode;
                undoTenBit();
                // Teardown fails exactly like an admission failure must be diagnosable: the
                // stage alone ("12 at stage 13") named nothing. Publish the first teardown
                // failure (it would otherwise vanish behind the next handoff's Fail*) and log
                // every rollback verdict plus the exact register that disagreed.
                publishHiDpiFailure(o, "hidpi teardown");
                PFBLOG("setDisplayMode 0x%x: restore to the firmware surface failed (%d at stage %d) "
                       "detail=0x%x failedStage=%d home=%d ctx=%d regs=%d reg=0x%x expected=0x%x got=0x%x; "
                       "mode 0x%x stays",
                       (unsigned)mode, (int)o.tx.status, (int)o.tx.stage, o.tx.failDetail,
                       (int)o.tx.failedStage, (int)o.tx.homeConfirmed, (int)o.tx.contextReleased,
                       (int)o.tx.registersRestored, o.tx.failReg, o.tx.failExpected, o.tx.failGot,
                       fModes.mode[priorMode].id);
                return kIOReturnUnsupported;
            }
        }
        PFBLOG("setDisplayMode 0x%x: backing %ux%u raster %ux%u%s", (unsigned)mode, e.backingW, e.backingH,
               e.rasterW, e.rasterH, e.scaled ? " (scaled)" : "");
        if (drrTargetActive && (e.vTotal != fVTotal || e.refreshMilliHz != fRefreshMilliHz)) {
            const uint32_t priorVTotal = fVTotal;
            const uint32_t priorRefresh = fRefreshMilliHz;
            fVTotal = e.vTotal;
            fRefreshMilliHz = e.refreshMilliHz;
            fFrameNs = e.refreshMilliHz ? (1000000000000ull / e.refreshMilliHz) : fFrameNs;
            fPanelTiming.vTotal = e.vTotal;
            nanoseconds_to_absolutetime(fFrameNs, &gPhxFrameAbs);
            PFBLOG("DRR: active vTotal %u -> %u, refresh %u -> %u mHz, frame %llu us",
                   priorVTotal, fVTotal, priorRefresh, fRefreshMilliHz,
                   (unsigned long long)(fFrameNs / 1000));
            scheduleVblResync();
        }
        // A native return (end()) or a fresh scaled publish both move the resume-pending bit;
        // republish it so the property never describes a mode that is no longer pending.
        publishHiDpiResume();
        publishCurrentMode();
        // The backing/raster geometry just changed; a cursor programmed for the old one must not
        // survive the switch (wrong coordinates and DST offset). fZcLock is held.
        curModeChangedLocked();
        if (depth != priorDepth) {
            if (depth == phx::fb10::kDepth8) (void)tenBitRestoreLocked();
            __atomic_store_n(&fActiveDepth, depth, __ATOMIC_RELEASE);
            PFBLOG("setDisplayMode 0x%x: depth %u -> %u (30-bit %s)", (unsigned)mode,
                   (unsigned)priorDepth, (unsigned)depth, depth == phx::fb10::kDepth10 ? "on" : "off");
        }
        // Refresh the driver's own register snapshot and its read-only IORegistry view after
        // every modeset, so live acceptance reads the exact state the pipe is scanning.
        captureTenBitDcnLocked();
        publishTenBitState();
        publishDrrState();
        // Item #38: the mode switch rebinds the display; re-program the user brightness exactly
        // (a pre-transition transient dim must not survive the rebind). fBlLock nests under fZcLock.
        (void)backlightRestoreUser("mode-set");
        return kIOReturnSuccess;
    }

public:

    // Every enumerated mode uses the SAME fixed panel raster. A scaled mode only adds the
    // backing dimensions through the scaling fields; macOS derives the logical size from the
    // backing and the HiRes flag. Timing itself is read-only and never reprograms the pipe.
    IOReturn getTimingInfoForDisplayMode(IODisplayModeID mode, IOTimingInformation *info) override {
        ensureModes();
        const phx::hidpi::ModeEntry *e = phx::hidpi::find(fModes, mode);
        if (!e || !info) return kIOReturnUnsupportedMode;
        bzero(info, sizeof(*info));
        info->appleTimingID = kIOTimingIDInvalid;
        if (fPanelTimingValid) {
            const auto &p = fPanelTiming;
            auto &t = info->detailedInfo.v2;
            t.pixelClock = p.pixelClock;
            // Clock error bounds are unknown. Leave min/max zero: do not opt into IOFB's clock-based VBL throttling.
            t.horizontalActive = p.width; t.horizontalBlanking = p.hTotal - p.width;
            t.horizontalSyncOffset = p.hSyncOffset; t.horizontalSyncPulseWidth = p.hSyncWidth;
            t.verticalActive = p.height;
            const uint32_t modeVTotal = e->vTotal ? e->vTotal : p.vTotal;
            t.verticalBlanking = (modeVTotal > p.height ? modeVTotal - p.height : p.vTotal - p.height);
            t.verticalSyncOffset = p.vSyncOffset; t.verticalSyncPulseWidth = p.vSyncWidth;
            t.signalConfig = kIODigitalSignal;
            t.horizontalSyncConfig = p.hPositive ? kIOSyncPositivePolarity : 0;
            t.verticalSyncConfig = p.vPositive ? kIOSyncPositivePolarity : 0;
            if (e->scaled) {
                t.horizontalScaled = e->backingW; t.verticalScaled = e->backingH;
                // The DCN scaler fills the fixed raster exactly; it has no border/letterbox
                // mode, so stretch-to-fit is the only truthful scaling description.
                t.scalerFlags = phx::hidpi::kScaleStretchToFit;
            }
            info->flags = kIODetailedTimingValid | (e->scaled ? kIOScalingInfoValid : 0);
        }
        return kIOReturnSuccess;
    }
    // macOS asks whether a detailed timing it derived from the EDID can be programmed. This
    // framebuffer never reprograms the pipe, so only the firmware's own timing is accepted;
    // anything else is refused with a logged reason. Insets, borders, rotation and a single
    // scaled axis are refused explicitly (see phx_hidpi_modes.h).
    IOReturn validateDetailedTiming(void *description, IOByteCount descripSize) override {
        refreshPanelSizeFromEdid();
        ensureModes();
        if (!description) return kIOReturnBadArgument;
        IODetailedTimingInformationV2 *d = nullptr;
        if (descripSize == sizeof(IOFBDisplayModeDescription))
            d = &((IOFBDisplayModeDescription *)description)->timingInfo.detailedInfo.v2;
        else if (descripSize == sizeof(IODetailedTimingInformationV2))
            d = (IODetailedTimingInformationV2 *)description;
        if (!d) return kIOReturnBadArgument;
        phx::hidpi::TimingDescriptor t{};
        t.hActive = d->horizontalActive; t.vActive = d->verticalActive;
        t.hBlank = d->horizontalBlanking; t.vBlank = d->verticalBlanking;
        t.hSyncOffset = d->horizontalSyncOffset; t.hSyncWidth = d->horizontalSyncPulseWidth;
        t.vSyncOffset = d->verticalSyncOffset; t.vSyncWidth = d->verticalSyncPulseWidth;
        t.hScaled = d->horizontalScaled; t.vScaled = d->verticalScaled;
        t.hScaledInset = d->horizontalScaledInset; t.vScaledInset = d->verticalScaledInset;
        t.hBorder = d->horizontalBorderLeft > d->horizontalBorderRight ? d->horizontalBorderLeft : d->horizontalBorderRight;
        t.vBorder = d->verticalBorderTop > d->verticalBorderBottom ? d->verticalBorderTop : d->verticalBorderBottom;
        t.scalerFlags = d->scalerFlags;
        t.signalConfig = d->signalConfig;
        t.hSyncConfig = d->horizontalSyncConfig; t.vSyncConfig = d->verticalSyncConfig;
        t.pixelClock = d->pixelClock;
        phx::hidpi::Refusal why = phx::hidpi::kNone;
        if (!phx::hidpi::validateTiming(t, fPanelInfo, fModeLimits, why)) {
            PFBLOG("validateDetailedTiming: %ux%u+%u+%u (backing %ux%u, flags 0x%x) refused (reason %d)",
                   t.hActive, t.vActive, t.hBlank, t.vBlank, t.hScaled ? t.hScaled : t.hActive,
                   t.vScaled ? t.vScaled : t.vActive, (unsigned)t.scalerFlags, (int)why);
            return kIOReturnUnsupportedMode;
        }
        if (descripSize == sizeof(IOFBDisplayModeDescription)) {
            IODisplayModeInformation *info = &((IOFBDisplayModeDescription *)description)->info;
            info->maxDepthIndex = static_cast<IOIndex>(phx::fb10::maxDepthIndex(tenBitEligible()));
            info->nominalWidth = t.hScaled ? t.hScaled : t.hActive;
            info->nominalHeight = t.vScaled ? t.vScaled : t.vActive;
            const phx::panelsize::Size size{fPanelWidthMm, fPanelHeightMm};
            phx::panelsize::fillImageDimensions(*info, size);
        }
        return kIOReturnSuccess;
    }
    IOReturn setDetailedTimings(OSArray *array) override {
        ensureModes();
        unsigned total = array ? (unsigned)array->getCount() : 0u, valid = 0, malformed = 0;
        for (unsigned i = 0; i < total; ++i) {
            OSData *data = OSDynamicCast(OSData, array->getObject(i));
            if (!data || data->getLength() < sizeof(IODetailedTimingInformationV2)) { ++malformed; continue; }
            const auto *d = (const IODetailedTimingInformationV2 *)data->getBytesNoCopy();
            phx::hidpi::TimingDescriptor t{};
            t.hActive = d->horizontalActive; t.vActive = d->verticalActive;
            t.hBlank = d->horizontalBlanking; t.vBlank = d->verticalBlanking;
            t.hSyncOffset = d->horizontalSyncOffset; t.hSyncWidth = d->horizontalSyncPulseWidth;
            t.vSyncOffset = d->verticalSyncOffset; t.vSyncWidth = d->verticalSyncPulseWidth;
            t.hScaled = d->horizontalScaled; t.vScaled = d->verticalScaled;
            t.hScaledInset = d->horizontalScaledInset; t.vScaledInset = d->verticalScaledInset;
            t.hBorder = d->horizontalBorderLeft > d->horizontalBorderRight ? d->horizontalBorderLeft : d->horizontalBorderRight;
            t.vBorder = d->verticalBorderTop > d->verticalBorderBottom ? d->verticalBorderTop : d->verticalBorderBottom;
            t.scalerFlags = d->scalerFlags;
            t.signalConfig = d->signalConfig;
            t.hSyncConfig = d->horizontalSyncConfig; t.vSyncConfig = d->verticalSyncConfig;
            t.pixelClock = d->pixelClock;
            phx::hidpi::Refusal why = phx::hidpi::kNone;
            (void)phx::hidpi::validateTiming(t, fPanelInfo, fModeLimits, why);
            valid += why == phx::hidpi::kNone;
        }
        PFBLOG("setDetailedTimings: %u timing(s) offered (%u match the panel, %u malformed); the fixed %u-mode set stays authoritative",
               total, valid, malformed, fModes.count);
        publishCurrentMode();
        return kIOReturnSuccess;
    }
    IOItemCount getConnectionCount() override { return 1; }
    IOReturn registerForInterruptType(IOSelect type, IOFBInterruptProc proc, OSObject *target, void *ref, void **iref) override {
        if (type == kIOFBVBLInterruptType) {
            for (Irq &q : fVbl) if (!q.proc) {
                q.target = target; q.ref = ref; __atomic_store_n(&q.proc, proc, __ATOMIC_RELEASE);
                PFBLOG("VBL handler %u: %s", (unsigned)(&q - fVbl), target ? target->getMetaClass()->getClassName() : "(no target)");
                if (iref) *iref = &q;
                return kIOReturnSuccess;
            }
            PFBLOG("VBL handler refused: all %u taken", (unsigned)(sizeof fVbl / sizeof fVbl[0]));
            return kIOReturnNoResources;
        }
        if (type == kIOFBConnectInterruptType) {
            // Publish target/ref before the proc: the notify path loads proc with acquire and
            // then reads the triple, so a half-written slot is never observed.
            fConnect.target = target;
            fConnect.ref = ref;
            __atomic_store_n(&fConnect.proc, proc, __ATOMIC_RELEASE);
            if (iref) *iref = &fConnect;
            return kIOReturnSuccess;
        }
        return kIOReturnUnsupported;
    }
    IOReturn unregisterInterrupt(void *iref) override {
        for (Irq &q : fVbl) if (iref == &q) __atomic_store_n(&q.proc, (IOFBInterruptProc)nullptr, __ATOMIC_RELEASE);
        if (iref == &fConnect) __atomic_store_n(&fConnect.proc, (IOFBInterruptProc)nullptr, __ATOMIC_RELEASE);
        return kIOReturnSuccess;
    }
    IOReturn setInterruptState(void *, UInt32) override { return kIOReturnSuccess; }
    IOReturn setGammaTable(UInt32, UInt32, UInt32, void *) override { return kIOReturnSuccess; }
    IOReturn setGammaTable(UInt32, UInt32, UInt32, void *, bool) override { return kIOReturnSuccess; }
    IOReturn setCLUTWithEntries(IOColorEntry *, UInt32, UInt32, IOOptionBits) override { return kIOReturnSuccess; }
    IOReturn setApertureEnable(IOPixelAperture, IOOptionBits) override { return kIOReturnSuccess; }
    IOReturn setStartupDisplayMode(IODisplayModeID, IOIndex) override { return kIOReturnSuccess; }
    // power and connection answers as NullMoth's NMIntelFB/NVRMFB give them: acknowledge at once, never queue on the
    // controller thread (a base-class power change waited 45 s for an acknowledge and froze WindowServer restarts)
    IOReturn setPowerState(unsigned long ordinal, IOService *) override {
        // Layer 3: no asynchronous flip may program while HOME is taken for sleep. Hold FIRST
        // (an idle engine between frames must be quiesced too), then drain BEFORE fZcLock (the
        // worker's zcFlip takes that lock; a blocking drain under it would deadlock). The hold is
        // recorded so exactly one wake resumes it; a duplicate sleep does not hold twice.
        if (ordinal == 0) {
            if (phxAccelIopAsyncReady() && !fPowerStateAsyncHeld) {
                phxAccelIopAsyncHoldAll();
                fPowerStateAsyncHeld = true;
            }
            if (phxAccelIopAsyncReady()) (void)phxAccelIopAsyncDrainAll();
        }
        // System sleep is display sleep for the frame path: recorded before HOME under the
        // same domain the producer uses, so a frame racing the transition is dropped under
        // the asleep counter rather than as a latch failure.
        if (fZcLock) IOLockLock(fZcLock);
        fDisplayAsleep = ordinal == 0;
        // A system sleep or wake revokes the exported disable proof for the
        // same reason as displayPower(), including while the gate is off.  The
        // domain is already held here, so take the locked entry.
        zcNotePowerTransitionLocked();
        hiDpiPower(ordinal != 0);
        if (ordinal == 0) {
            // curDisableImmediate() takes fZcLock itself: call the already-owned variant
            // instead, or system sleep deadlocks on the non-recursive lock. The converted image
            // survives sleep; only visibility is cleared, so wake can reprogram immediately.
            fCurVisible = false;
            curDisableOwned();
            (void)zcHomeLocked(true, phx::dcnzc::kHomeReasonSleep);
        }
        if (fZcLock) IOLockUnlock(fZcLock);
        if (ordinal != 0 && fPowerStateAsyncHeld) {
            phxAccelIopAsyncResumeAll();
            fPowerStateAsyncHeld = false;
        }
        handleEvent(ordinal ? kIOFBNotifyDidPowerOn : kIOFBNotifyWillPowerOff);
        return kIOPMAckImplied;
    }
    IOReturn setAttribute(IOSelect attribute, uintptr_t value) override {
        trace("attr", attribute, value);
        if (attribute == kIOFBRedGammaScaleAttribute || attribute == kIOFBGreenGammaScaleAttribute ||
            attribute == kIOFBBlueGammaScaleAttribute) {
            const unsigned channel = attribute == kIOFBRedGammaScaleAttribute ? 0 :
                (attribute == kIOFBGreenGammaScaleAttribute ? 1 : 2);
            fGammaScale[channel] = value;
            return kIOReturnSuccess;
        }
        if (attribute == kIOWindowServerActiveAttribute) return kIOReturnSuccess;
        if (attribute == kIOPowerAttribute) {
            // Layer 3: display power-off takes HOME under fZcLock, so quiesce the asynchronous
            // worker without blocking first (a blocking drain here would wait on the very lock
            // the worker's zcFlip needs). Readiness, not activity: an idle engine between frames
            // must be held too. One hold per source; power-on resumes only that hold.
            if (value == 0 && phxAccelIopAsyncReady() && !fAttrPowerAsyncHeld) {
                phxAccelIopAsyncHoldAll();
                fAttrPowerAsyncHeld = true;
            }
            // One non-recursive domain covers Adapter power, cursor disable and HOME. The
            // inner entries are already-owned variants; re-locking here would deadlock.
            if (fZcLock) IOLockLock(fZcLock);
            hiDpiPower(value != 0);
            displayPower(value != 0);
            if (fZcLock) IOLockUnlock(fZcLock);
            if (value != 0 && fAttrPowerAsyncHeld) {
                phxAccelIopAsyncResumeAll();
                fAttrPowerAsyncHeld = false;
            }
            if (value) { IOReturn r = IOFramebuffer::setAttribute(attribute, value); handleEvent(kIOFBNotifyDidPowerOn);
                         return r == kIOReturnUnsupported ? kIOReturnSuccess : r; }
            handleEvent(kIOFBNotifyWillPowerOff);
            IOReturn r = IOFramebuffer::setAttribute(attribute, value);
            return r == kIOReturnUnsupported ? kIOReturnSuccess : r;
        }
        return IOFramebuffer::setAttribute(attribute, value);
    }
    IOReturn getAttribute(IOSelect attribute, uintptr_t *value) override {
        if (attribute == kIOHardwareCursorAttribute) {
            if (value) *value = (fCurBufReady && fMmio && fMmio->getLength() >= phx::dcnzc::kMinMmioBytes &&
                                 !fCurTripped) ? 1u : 0u;
            return kIOReturnSuccess;
        }
        if (attribute == kIOFBRedGammaScaleAttribute || attribute == kIOFBGreenGammaScaleAttribute ||
            attribute == kIOFBBlueGammaScaleAttribute) {
            const unsigned channel = attribute == kIOFBRedGammaScaleAttribute ? 0 :
                (attribute == kIOFBGreenGammaScaleAttribute ? 1 : 2);
            if (value) *value = fGammaScale[channel];
            return kIOReturnSuccess;
        }
        if (attribute == kIOWindowServerActiveAttribute) { if (value) *value = 1; return kIOReturnSuccess; }
        return IOFramebuffer::getAttribute(attribute, value);
    }
    IOReturn setCursorImage(void *cursorImage) override {
        if (!fZcLock) return kIOReturnUnsupported;
        if (fCurTripped || fStopping || !fCurBufReady || !fCurScratch) {
            IOLockLock(fZcLock);
            fCurHasImage = false;
            curDisableLocked();
            IOLockUnlock(fZcLock);
            return kIOReturnUnsupported;
        }

        // IOFramebuffer passes cursor frame index 0..N as cursorImage (0 is the normal cursor
        // AND is also used during postOpen/processConnectChange capability probing to populate
        // IOFBCursorInfo). Always invoke convertCursorImage first so IOFBCursorInfo is recorded.
        IOHardwareCursorDescriptor desc;
        bzero(&desc, sizeof(desc));
        desc.majorVersion = kHardwareCursorDescriptorMajorVersion;
        desc.minorVersion = kHardwareCursorDescriptorMinorVersion;
        desc.height = phx::dcncur::kMaxCursorDim;
        desc.width = phx::dcncur::kMaxCursorDim;
        desc.bitDepth = 32;
        desc.numColors = 0;
        desc.flags = 0;
        desc.supportedSpecialEncodings = 0;

        IOHardwareCursorInfo info;
        bzero(&info, sizeof(info));
        info.majorVersion = kHardwareCursorInfoMajorVersion;
        info.minorVersion = kHardwareCursorInfoMinorVersion;
        info.hardwareCursorData = reinterpret_cast<UInt8 *>(fCurScratch);
        if (!convertCursorImage(cursorImage, &desc, &info)) {
            IOLockLock(fZcLock);
            fCurHasImage = false;
            curDisableLocked();
            IOLockUnlock(fZcLock);
            return kIOReturnUnsupported;
        }
        uint32_t pitchPixels = 0, hwPitch = 0, lpc = 0;
        if (!phx::dcncur::selectCursorPitch(info.cursorWidth, pitchPixels, hwPitch) ||
            !phx::dcncur::selectLinesPerChunk32bpp(info.cursorWidth, lpc) ||
            info.cursorHeight == 0 || info.cursorHeight > phx::dcncur::kMaxCursorDim) {
            OSAddAtomic64(1, &gCurErrors);
            IOLockLock(fZcLock);
            fCurHasImage = false;
            curDisableLocked();
            IOLockUnlock(fZcLock);
            return kIOReturnUnsupported;
        }

        IOLockLock(fZcLock);
        if (fCurTripped || fStopping || !fCurBufReady || !fCurKva || !fCurScratch) {
            fCurHasImage = false;
            curDisableLocked();
            IOLockUnlock(fZcLock);
            return kIOReturnUnsupported;
        }
        const uint32_t nextBuf = fCurBufIdx ^ 1u;
        uint32_t *dst = fCurKva + static_cast<uint64_t>(nextBuf) *
            (phx::dcncur::kCursorSlotBytes / sizeof(uint32_t));
        if (!phx::dcncur::repackCursorImage32(
                fCurScratch, info.cursorWidth, info.cursorHeight,
                dst, pitchPixels, phx::dcncur::kCursorSlotBytes / sizeof(uint32_t))) {
            OSAddAtomic64(1, &gCurErrors);
            fCurHasImage = false;
            curDisableLocked();
            IOLockUnlock(fZcLock);
            return kIOReturnUnsupported;
        }
        curFlushSlot(nextBuf);
        if (fCurVramReady && fCurVramKva) {
            const uint64_t slotDwords = phx::dcncur::kCursorSlotBytes / sizeof(uint32_t);
            volatile uint32_t *vramDst = fCurVramKva + static_cast<uint64_t>(nextBuf) * slotDwords;
            for (uint64_t i = 0; i < slotDwords; ++i) vramDst[i] = dst[i];
            __asm__ __volatile__("sfence" ::: "memory");
        }
        fCurBufIdx = nextBuf;
        fCurWidth = info.cursorWidth;
        fCurHeight = info.cursorHeight;
        fCurPitchPixels = pitchPixels;
        fCurHwPitch = hwPitch;
        fCurLpc = lpc;
        fCurHasImage = true;
        // Snapshot what the DCN fetch will read from this BO (width x height at the hardware pitch).
        fCurDiagStats = phx::dcncur::CursorImageStats{};
        fCurDiagValid = phx::dcncur::computeCursorImageStats(
            dst, info.cursorWidth, info.cursorHeight, pitchPixels,
            phx::dcncur::kCursorSlotBytes / sizeof(uint32_t), fCurDiagStats);
        fCurDiagPitch = pitchPixels;
        // Cache the converted image even while the gate is off or zero-copy is not armed yet.
        // The caller gets kIOReturnUnsupported so IOFramebuffer keeps its software cursor, but a
        // later gate enable or zero-copy latch programs this image without waiting for
        // WindowServer to send it again.
        using namespace phx::dcncur;
        const bool gate = __atomic_load_n(&gPhxHwCursor, __ATOMIC_ACQUIRE);
        CursorEligibility eligible = cursorEligibility(gate);
        if (cursorUpdateAction(eligible) != CursorAction::kProgram) {
            curDisableLocked();
            const CursorDiagSnapshot snap = snapshotCursorDiagLocked();
            IOLockUnlock(fZcLock);
            publishCursorDiag(snap);
            return kIOReturnUnsupported;
        }
        const bool ok = curProgramLocked();
        if (!ok) {
            fCurHasImage = false;
            curDisableLocked();
        }
        const CursorDiagSnapshot snap = snapshotCursorDiagLocked();
        IOLockUnlock(fZcLock);
        publishCursorDiag(snap);
        if (!ok) return kIOReturnUnsupported;
        OSAddAtomic64(1, &gCurImages);
        return kIOReturnSuccess;
    }
    IOReturn setCursorState(SInt32 x, SInt32 y, bool visible) override {
        if (!fZcLock) return kIOReturnSuccess;
        IOLockLock(fZcLock);
        fCurX = x;
        fCurY = y;
        fCurVisible = visible;
        using namespace phx::dcncur;
        const bool gate = __atomic_load_n(&gPhxHwCursor, __ATOMIC_ACQUIRE);
        CursorEligibility eligible = cursorEligibility(gate);
        if (cursorUpdateAction(eligible) != CursorAction::kProgram) {
            curDisableLocked();
            IOLockUnlock(fZcLock);
            return kIOReturnSuccess;
        }
        const PositionRegs pos = computeCursorPosition(
            fCurX, fCurY, fCurVisible, fCurWidth, fCurHeight, cursorMapping());
        // Cold hidden -> visible transition: program the full cursor attribute + VRAM address +
        // TTU repair batch so the first visible frame never enables stale attributes.
        if (!fCurHwEnabled && pos.visible) {
            const bool ok = curProgramLocked();
            IOLockUnlock(fZcLock);
            if (ok) OSAddAtomic64(1, &gCurMoves);
            return kIOReturnSuccess;
        }
        if (!zcLockOtg(true)) {
            OSAddAtomic64(1, &gCurErrors);
            IOLockUnlock(fZcLock);
            return kIOReturnSuccess;
        }
        const uint32_t priorCtl = zcRead(kRegCursorControl);
        const uint32_t priorCnvc = zcRead(kRegCnvcCur0Control);
        bool ok = priorCtl != UINT32_MAX && priorCnvc != UINT32_MAX;
        if (ok && pos.visible) {
            ok &= zcWrite(kRegCursorPosition, pos.positionReg);
            ok &= zcWrite(kRegCursorHotSpot, pos.hotSpotReg);
            ok &= zcWrite(kRegCursorDstOffset, pos.dstOffsetReg);
        }
        if (ok) {
            ok &= zcWrite(kRegCursorControl, encodeCursorControl(
                priorCtl, pos.visible, kCursorModeDefault, fCurHwPitch, fCurLpc));
            ok &= zcWrite(kRegCnvcCur0Control, encodeCnvcCursorControl(
                priorCnvc, pos.visible, kCursorModeDefault));
        }
        if (ok) {
            fCurHwEnabled = pos.visible;
        } else {
            fCurTripped = true;
            phxAccelZcNoteCursorFault();
            OSAddAtomic64(1, &gCurErrors);
            curWriteDisabledInLock();
        }
        (void)zcLockOtg(false);
        IOLockUnlock(fZcLock);
        if (ok) OSAddAtomic64(1, &gCurMoves);
        return kIOReturnSuccess;
    }
    IOReturn setAttributeForConnection(IOIndex idx, IOSelect attribute, uintptr_t value) override {
        trace("conn", attribute, value);
        switch (attribute) {
        case kConnectionPower:
            // The connection sleep entry uses the same domain as system sleep and the
            // kIOPower attribute: Adapter power, cursor and HOME belong to one
            // acquisition, and Adapter suspend/resume must not be omitted here.
            if (fZcLock) IOLockLock(fZcLock);
            hiDpiPower(value != 0);
            displayPower(value != 0);
            if (fZcLock) IOLockUnlock(fZcLock);
            return kIOReturnSuccess;
        case kConnectionColorModesSupported: case kConnectionColorDepthsSupported:
        case kConnectionControllerColorDepth: case kConnectionControllerDepthsSupported: case kConnectionColorMode:
        case kConnectionDisplayFlags: case kConnectionFlags:
            return kIOReturnSuccess;
        default: return IOFramebuffer::setAttributeForConnection(idx, attribute, value);
        }
    }
    IOReturn getAttributeForConnection(IOIndex idx, IOSelect attr, uintptr_t *value) override {
        if (idx != 0 || !value) return kIOReturnBadArgument;
        switch (attr) {
        case kConnectionEnable: case kConnectionCheckEnable: *value = 1; return kIOReturnSuccess;
        case kConnectionFlags: *value = kIOConnectionBuiltIn; return kIOReturnSuccess;
        case kConnectionColorModesSupported: case kConnectionColorMode: *value = 0x00000001; return kIOReturnSuccess;
        case kConnectionColorDepthsSupported: case kConnectionControllerColorDepth: case kConnectionControllerDepthsSupported:
            *value = 0x00000002; return kIOReturnSuccess;
        default: return IOFramebuffer::getAttributeForConnection(idx, attr, value);
        }
    }
    IOReturn connectFlags(IOIndex, IODisplayModeID, IOOptionBits *flags) override {
        if (flags) *flags = kDisplayModeValidFlag | kDisplayModeSafeFlag | kDisplayModeDefaultFlag;
        return kIOReturnSuccess;
    }
    // The accelerator's display pipe asks for the scan-out: its CPU mapping (frames are copied in) and its physical
    // address in the GPU's VRAM aperture. With no address the pipe got no framebuffer resource, and IOAcceleratorFamily
    // marks a display pipe active only once one exists (init_framebuffer_resource sets +0x298): every WindowServer
    // transaction ended kIOReturnNotReady and no frame reached the panel (2026-10-20).
    // The scan-out through the carve-out, once PhxBringup has published where the carve-out sits (phx-fb-phys) and only
    // if that view holds the pixels the BAR shows. NULL (copy through the BAR) until then.
    IOMemoryMap *aliasMap() {
        if (fAliasMap || phx780m::aliasExhausted(fAliasTries, fAliasWaits)) return fAliasMap;
        if (!OSCompareAndSwap(0, 1, &fAliasBusy)) return nullptr;
        if (!fAliasMap) {
            uint64_t fbPhys = 0, barOff = ~0ull;
            if (OSIterator *it = fPCI->getChildIterator(gIOServicePlane)) {
                while (OSObject *o = it->getNextObject()) {
                    IORegistryEntry *e = OSDynamicCast(IORegistryEntry, o);
                    OSNumber *n = e ? OSDynamicCast(OSNumber, e->getProperty("phx-fb-phys")) : nullptr;
                    if (n) { fbPhys = n->unsigned64BitValue(); break; }
                }
                it->release();
            }
            for (uint32_t i = 0; i < fPCI->getDeviceMemoryCount(); i++) {
                IODeviceMemory *dm = fPCI->getDeviceMemoryWithIndex(i);
                if (dm && fBase >= dm->getPhysicalAddress() && fBase - dm->getPhysicalAddress() < dm->getLength()) {
                    barOff = fBase - dm->getPhysicalAddress();
                    break;
                }
            }
            // PhxBringup can publish the carve-out after this framebuffer's first presents. That is a wait, not a
            // failed check: counting three early presents as verification failures pinned the session to the BAR copy
            // path (~110 ms a frame at 2560x1600) for its whole life. Only a real pixel mismatch uses the budget.
            if (!phx780m::aliasCarveOutReady(fbPhys, barOff)) {
                if (!fAliasWaits++) PFBLOG("alias: carve-out not published yet (ram 0x%llx, BAR offset 0x%llx): retrying", fbPhys, barOff);
                fAliasBusy = 0;
                return fAliasMap;
            }
            fAliasTries++;
            const uint64_t phys = fbPhys + barOff, bytes = (uint64_t)fRowBytes * fHeight;
            IOMemoryMap *m = nullptr;
            if (IODeviceMemory *dm = IODeviceMemory::withRange(phys, bytes)) { m = dm->map(kIOMapWriteCombineCache); dm->release(); }
            if (m) {
                const volatile uint32_t *a = (const volatile uint32_t *)m->getVirtualAddress();
                const volatile uint32_t *b = (const volatile uint32_t *)fSurfMap->getVirtualAddress();
                const uint64_t words = bytes / 4, step = phx780m::aliasSampleStep(words);
                unsigned same = 0, nz = 0, n = 0;
                for (uint64_t w = 0; w < words; w += step, n++) { const uint32_t x = a[w], y = b[w]; same += x == y; nz += y != 0; }
                PFBLOG("alias: scan-out at BAR offset 0x%llx = system RAM 0x%llx: %u of %u samples match the BAR (%u non-zero)",
                       barOff, phys, same, n, nz);
                if (phx780m::aliasSamplesMatch(same, n, nz)) fAliasMap = m; else m->release();
            } else {
                PFBLOG("alias: carve-out 0x%llx, scan-out BAR offset 0x%llx: no system-RAM view, copying through the BAR", fbPhys, barOff);
            }
        }
        fAliasBusy = 0;
        return fAliasMap;
    }
    IOReturn callPlatformFunction(const OSSymbol *fn, bool wait, void *p1, void *p2, void *p3, void *p4) override {
        if (fn && fn->isEqualTo(PHX_FB_FN_ZEROCOPY_FLIP))
            return zcFlip(static_cast<PhxZeroCopyFlipRequest *>(p1));
        if (fn && fn->isEqualTo(PHX_FB_FN_ZEROCOPY_HOME))
            return zcHome(true, phx::dcnzc::kHomeReasonPlatform);
        if (fn && fn->isEqualTo(NVRM_VRAM_FN_SCANOUT)) {
            NVRMVramRequest *r = (NVRMVramRequest *)p1;
            if (!r || r->version != NVRM_VRAM_ABI_VERSION) return kIOReturnBadArgument;
            if (!fSurfMap) return kIOReturnNotReady;
            IOMemoryMap *alias = gAlias ? aliasMap() : nullptr;
            r->kva = (void *)(alias ? alias : fSurfMap)->getVirtualAddress();
            r->phys = fBase; r->actualSize = round_page_64((uint64_t)fRowBytes * fHeight);
            r->width = fWidth; r->height = fHeight; r->pitch = fRowBytes;
            // Item #47: the CPU-copy fallback must write the pixels the pipe is interpreting.
            r->bitsPerComponent = tenBitActive() ? 10u : 8u;
            return kIOReturnSuccess;
        }
        if (fn && fn->isEqualTo(NVRM_VRAM_FN_ALLOC)) return vramAlloc((NVRMVramRequest *)p1);
        if (fn && fn->isEqualTo(NVRM_VRAM_FN_FREE)) return vramFree((NVRMVramRequest *)p1);
        if (fn && (fn->isEqualTo(NVRM_GPUVA_FN_HANDLES) || fn->isEqualTo(NVRM_GPUVA_FN_ALLOC) || fn->isEqualTo(NVRM_GPUVA_FN_MAP) ||
                   fn->isEqualTo(NVRM_GPUVA_FN_FREE)))
            return rmCall(fn, p1);
        return IOFramebuffer::callPlatformFunction(fn, wait, p1, p2, p3, p4);
    }
};

OSDefineMetaClassAndStructors(PhxAMDFB, IOFramebuffer)

// The scaled transaction's release channel (phx::dcnzc::scaledRelease). A plain function pointer carries no
// instance; the one published framebuffer owns the lease ring, and stop() clears the pointer before the instance
// goes away. A lease the ring no longer holds was already retired by HOME or a newer frame's latch.
static void zcScaledReleaseThunk(uint64_t lease)
{
    if (PhxAMDFB *fb = __atomic_load_n(&gPhxFbInstance, __ATOMIC_ACQUIRE))
        fb->releaseScaledLease(lease);
}

// The panel's brightness as a display parameter. IOGraphics looks for parameter handlers under the framebuffer, and
// takes a built-in TFT panel for a backlit one (AppleBacklightDisplay) only while a service named "backlight" exists.
class PhxBacklight : public IODisplayParameterHandler {
    OSDeclareDefaultStructors(PhxBacklight)
    PhxAMDFB *fFB = nullptr;
    uint32_t fLevel = kBlMax;
public:
    static PhxBacklight *withFramebuffer(PhxAMDFB *fb) {
        PhxBacklight *b = new PhxBacklight;
        if (b && !b->init()) OSSafeReleaseNULL(b);
        // Item #38: the handler starts on the persistent user target adopted by start(), never on a raw
        // hardware/PWM reading (which may be a transient dim step or the quantised 1 % floor).
        if (b) { b->fFB = fb; b->fLevel = fb->backlightUserLevel(); }
        return b;
    }
    bool setDisplay(IODisplay *display) override {
        if (!display) return true;
        OSObject *p = display->copyProperty(gIODisplayParametersKey);
        OSDictionary *cur = OSDynamicCast(OSDictionary, p);
        OSDictionary *params = cur ? OSDictionary::withDictionary(cur) : OSDictionary::withCapacity(2);
        OSSafeReleaseNULL(p);
        if (!params) return false;
        // Item #38: a display rebind republishes the user target even if a temporary power request last
        // dimmed the panel, and re-programs it on the eDP path. Never re-read the PWM into the parameter.
        fLevel = fFB->backlightRestoreUser("display-rebind");
        IODisplay::addParameter(params, gIODisplayBrightnessKey, 0, kBlMax);
        IODisplay::setParameter(params, gIODisplayBrightnessKey, (SInt32)fLevel);
        // CoreBrightness sets the linear ones, as an Intel MacBook's framebuffer offers them: with "brightness" alone
        // the slider moved and no parameter ever reached the panel (2026-10-25)
        const OSSymbol *linear[] = { gIODisplayLinearBrightnessKey, gIODisplayUsableLinearBrightnessKey };
        for (const OSSymbol *k : linear) { IODisplay::addParameter(params, k, 0, kBlMax); IODisplay::setParameter(params, k, (SInt32)fLevel); }
        display->setProperty(gIODisplayParametersKey, params);
        params->release();
        // Item #81: IODisplay attaches after IOFramebuffer::start() has already built
        // IOFBConfig; resolve the EDID physical size now and re-sense on a 0x0 -> known change.
        if (fFB) fFB->onDisplayAttached(display);
        PFBLOG("backlight: brightness parameter on %s, %u of %u", display->getName(), fLevel, kBlMax);
        return true;
    }
    // the last parameter set, in the registry: PhxAMDFB's log does not reach the unified log
    uint32_t fSets = 0;
    bool doIntegerSet(OSDictionary *, const OSSymbol *paramName, UInt32 value) override {
        setProperty("PhxLastParam", const_cast<OSSymbol *>(paramName)); setProperty("PhxLastValue", value, 32); setProperty("PhxSets", ++fSets, 32);
        fFB->trace(paramName->getCStringNoCopy(), 0x20202020, value);
        setProperty("PhxDark", fFB->backlightDark());
        if (paramName != gIODisplayBrightnessKey && paramName != gIODisplayLinearBrightnessKey
            && paramName != gIODisplayUsableLinearBrightnessKey) return false;
        if (!fFB->backlightSet(value)) return false;
        // fLevel is the persistent user target: a transient 0 dims the panel but does not change it.
        fLevel = fFB->backlightUserLevel();
        return true;
    }
    bool doDataSet(const OSSymbol *, OSData *) override { return false; }
    IOReturn setProperties(OSObject *properties) override {
        OSDictionary *d = OSDynamicCast(OSDictionary, properties);
        if (OSCollectionIterator *it = d ? OSCollectionIterator::withCollection(d) : nullptr) {
            while (const OSSymbol *k = OSDynamicCast(OSSymbol, it->getNextObject())) fFB->trace(k->getCStringNoCopy(), 0x2a2a2a2a, 0);
            it->release();
        }
        return kIOReturnUnsupported;
    }
    bool doUpdate() override { return true; }
};
OSDefineMetaClassAndStructors(PhxBacklight, IODisplayParameterHandler)

static IOService *phxBacklightCreate(PhxAMDFB *fb)
{
    PhxBacklight *b = PhxBacklight::withFramebuffer(fb);
    if (!b) return nullptr;
    b->setName("backlight");
    if (!b->attach(fb)) { b->release(); return nullptr; }
    b->registerService();
    return b;
}

// One boot per arming: `nvram phxfb-boot=1` lets the next start take the panel, and start removes the variable and
// commits NVRAM at once, so a boot that panics after this point comes back on the firmware framebuffer without hands.
static bool takeBootArming()
{
    IORegistryEntry *opts = IORegistryEntry::fromPath("/options", gIODTPlane);
    if (!opts) return false;
    OSObject *o = opts->copyProperty("phxfb-boot");
    const bool armed = o != nullptr;
    bool stuck = false;
    OSSafeReleaseNULL(o);
    if (armed) {
        opts->removeProperty("phxfb-boot");
        // the forced commit: the throttled one (IONVRAM-SYNCNOW) left the variable in flash once, and the boot after a
        // panic took the panel again (2026-10-20)
        if (OSString *why = OSString::withCString("phxfb")) { opts->setProperty("IONVRAM-FORCESYNCNOW-PROPERTY", why); why->release(); }
        o = opts->copyProperty("phxfb-boot");
        stuck = o != nullptr;
        PFBLOG("NVRAM phxfb-boot taken (%s)", stuck ? "STILL SET: removal refused, not taking the panel" : "removed and committed");
        OSSafeReleaseNULL(o);
    }
    opts->release();
    return armed && !stuck;
}

static bool hiResRequested()
{
    uint32_t bootArg = 0;
    if (PE_parse_boot_argn("phxfbhires", &bootArg, sizeof bootArg) && bootArg == 1) return true;
    IORegistryEntry *opts = IORegistryEntry::fromPath("/options", gIODTPlane);
    if (!opts) return false;
    OSObject *property = opts->copyProperty("phxfb-hidpi");
    opts->release();
    const auto *data = OSDynamicCast(OSData, property);
    const bool enabled = data && data->getLength() == 1 &&
        *static_cast<const uint8_t *>(data->getBytesNoCopy()) == '1';
    OSSafeReleaseNULL(property);
    return enabled;
}

// Item #47: the independent early boot gate. OpenCore's config.plist deletes boot-args on every
// boot, but an independent NVRAM variable is preserved, so `nvram phxfb-10bit=1` is the only
// reboot-persistent opt-in that needs no EFI edit. Read with the exact /options pattern that
// takeBootArming() and hiResRequested() already use (IODeviceTree, gIODTPlane); the value is
// parsed fail-closed by phx::fb10::nvramValueEnables().
static bool nvramTenBitGate()
{
    IORegistryEntry *opts = IORegistryEntry::fromPath("/options", gIODTPlane);
    if (!opts) return false;
    OSObject *property = opts->copyProperty("phxfb-10bit");
    opts->release();
    const auto *data = OSDynamicCast(OSData, property);
    const bool enabled = data && phx::fb10::nvramValueEnables(
        static_cast<const uint8_t *>(data->getBytesNoCopy()), data->getLength());
    OSSafeReleaseNULL(property);
    return enabled;
}

bool PhxAMDFB::start(IOService *provider)
{
    char arg[8];
    char policyArgs[96] = {};
    if (PE_parse_boot_argn("-phxoff", arg, sizeof arg)) strlcat(policyArgs, "-phxoff ", sizeof policyArgs);
    if (PE_parse_boot_argn("-phxzc_off", arg, sizeof arg)) strlcat(policyArgs, "-phxzc_off ", sizeof policyArgs);
    if (PE_parse_boot_argn("-phxzc_async_off", arg, sizeof arg)) strlcat(policyArgs, "-phxzc_async_off ", sizeof policyArgs);
    if (PE_parse_boot_argn("-phxhwcursor_off", arg, sizeof arg) ||
        PE_parse_boot_argn("-phxcursor_off", arg, sizeof arg)) strlcat(policyArgs, "-phxcursor_off ", sizeof policyArgs);
    if (PE_parse_boot_argn("-phxfboff", arg, sizeof arg)) strlcat(policyArgs, "-phxfboff ", sizeof policyArgs);
    if (PE_parse_boot_argn("-phxfb_m1", arg, sizeof arg)) strlcat(policyArgs, "-phxfb_m1 ", sizeof policyArgs);
    if (PE_parse_boot_argn("-phxfb_nvram_arm", arg, sizeof arg)) strlcat(policyArgs, "-phxfb_nvram_arm ", sizeof policyArgs);
    if (PE_parse_boot_argn("-phxselfstart_off", arg, sizeof arg)) strlcat(policyArgs, "-phxselfstart_off ", sizeof policyArgs);
    phxAccelZcPolicyInit(policyArgs);
    const phx::fb::M2BootPolicy bootPolicy = phx::fb::resolveM2BootPolicy(policyArgs);
    gPhxM2ArmPolicy = phx::m2::ArmPolicy(policyArgs);
    gPhxM2ManualOverride = false;
    gPhxM2ArmCompleted = false;
    gPhxM2ArmSucceeded = false;
    gPhxM2Fault = false;
    if (!bootPolicy.startFramebuffer) { PFBLOG("rescue policy selected M1 firmware framebuffer"); return false; }
    setProperty("phxfb-boot-mode", static_cast<unsigned long long>(bootPolicy.mode), 32);
    __atomic_store_n(&gPhxM2BootMode, static_cast<int>(bootPolicy.mode), __ATOMIC_RELEASE);
    if (bootPolicy.consumeNvramArming && !takeBootArming()) {
        PFBLOG("legacy NVRAM phxfb-boot not set: leaving the firmware framebuffer this boot");
        return false;
    }
    fPCI = OSDynamicCast(IOPCIDevice, provider);
    if (!fPCI) return false;
    // Phase 2 hardware generalization: resolve table-driven machine quirks from PCI subsystem IDs
    // (works even under OpenCore SMBIOS spoofing; unknown hosts receive NULLARC_QUIRK_GENERIC).
    {
        phx_machine_identity_t id{};
        id.pci_subsys_vendor = fPCI->configRead16(0x2c);
        id.pci_subsys_device = fPCI->configRead16(0x2e);
        fMachineQuirkMatched = phx_machine_quirk_match(&id, &fMachineQuirk);
        setProperty("PhxFBMachineQuirk", fMachineQuirk.profile_name);
        setProperty("PhxFBMachineQuirkId", phx_quirk_id_name(fMachineQuirk.id));
        setProperty("PhxFBMachineQuirkFlags", static_cast<unsigned long long>(fMachineQuirk.flags), 32);
    }
    if (OSNumber *consumed = OSDynamicCast(OSNumber, fPCI->getProperty("PhxDcnZeroCopyVmidsConsumed"))) {
        const uint32_t mask = consumed->unsigned32BitValue();
        fZcVmidsConsumed = (mask & ~phx::dcnzc::kAllSlotBits) ? phx::dcnzc::kAllSlotBits : mask;
    }
    if (OSIterator *it = fPCI->getChildIterator(gIOServicePlane)) {
        while (OSObject *o = it->getNextObject())
            if (o != this && OSDynamicCast(IOFramebuffer, o)) fBeside = true;
        it->release();
    }
    PE_Video v;
    bzero(&v, sizeof(v));
    IOPlatformExpert *pe = getPlatform();
    if (!pe || pe->getConsoleInfo(&v) != kIOReturnSuccess || !v.v_baseAddr || v.v_depth != 32 || !v.v_width || !v.v_height ||
        v.v_rowBytes < v.v_width * 4 || v.v_width > 16384 || v.v_height > 16384) {
        PFBLOG("no usable boot console (base 0x%lx %lux%lu depth %lu row %lu): leaving the firmware framebuffer",
               v.v_baseAddr, v.v_width, v.v_height, v.v_depth, v.v_rowBytes);
        return false;
    }
    fWidth = (uint32_t)v.v_width; fHeight = (uint32_t)v.v_height; fRowBytes = (uint32_t)v.v_rowBytes;
    // once the video console is up, the platform expert hands out the console's kernel mapping, not the physical
    // address. The GOP surface sits in one of the GPU's BARs (VRAM aperture): find the BAR whose start holds the same
    // pixels as the console mapping. (A descriptor over the mapping would need prepare(): getPhysicalSegment on an
    // unwired one panicked, 2026-10-20.)
    uint64_t base = v.v_baseAddr;
    if (base >= 0xFFFF800000000000ull) {
        const volatile uint32_t *con = (const volatile uint32_t *)(uintptr_t)base;
        const uint32_t probeWords = 64u * 1024u / 4u;
        uint64_t found = 0;
        for (uint32_t i = 0; i < fPCI->getDeviceMemoryCount() && !found; i++) {
            IODeviceMemory *dm = fPCI->getDeviceMemoryWithIndex(i);
            if (!dm || dm->getLength() < (IOByteCount)fRowBytes * fHeight) continue;
            IODeviceMemory *sub = IODeviceMemory::withSubRange(dm, 0, 64u * 1024u);
            IOMemoryMap *m = sub ? sub->map(kIOMapInhibitCache) : nullptr;
            OSSafeReleaseNULL(sub);
            if (!m) continue;
            const volatile uint32_t *bar = (const volatile uint32_t *)m->getVirtualAddress();
            uint32_t same = 0, nz = 0;
            for (uint32_t w = 0; w < probeWords; w++) { const uint32_t a = con[w], b = bar[w]; same += a == b; nz += a != 0; }
            PFBLOG("BAR index %u at 0x%llx: %u of %u words match the console (%u non-zero)", i,
                   (unsigned long long)dm->getPhysicalAddress(), same, probeWords, nz);
            if (same == probeWords && nz) found = dm->getPhysicalAddress();
            m->release();
        }
        if (!found) { PFBLOG("the console surface is in none of the GPU's BARs: leaving the firmware framebuffer"); return false; }
        base = found;
    }
    // early in boot the platform expert hands out the physical address with a flag in its low bits (0x820000001): taken
    // as is, every row WindowServer drew landed one byte off and the panel showed swapped colours (2026-10-20)
    base &= ~(uint64_t)PAGE_MASK;
    fBase = (IOPhysicalAddress)base;
    PFBLOG("console: %ux%u row %u depth %lu at physical 0x%llx", fWidth, fHeight, fRowBytes, v.v_depth, (unsigned long long)fBase);
    // The BAR holding the console bounds every system aperture we may publish: the scaled slice
    // (phx_hidpi_modes.h) must end inside it, and the helper refuses the slice otherwise.
    fConsoleBarBytes = 0;
    for (uint32_t i = 0; i < fPCI->getDeviceMemoryCount() && !fConsoleBarBytes; i++) {
        IODeviceMemory *dm = fPCI->getDeviceMemoryWithIndex(i);
        if (dm && fBase >= dm->getPhysicalAddress() && fBase - dm->getPhysicalAddress() < dm->getLength())
            fConsoleBarBytes = dm->getLength();
    }
    PFBLOG("console BAR: %llu bytes (scaled aperture would be offset 0x%llx + %llu)",
           (unsigned long long)fConsoleBarBytes, (unsigned long long)phx::hidpi::kScaledApertureOffset,
           (unsigned long long)phx::hidpi::kScaledApertureBytes);
    if (IODeviceMemory *sm = IODeviceMemory::withRange(fBase, (IOPhysicalLength)fRowBytes * fHeight)) {
        fSurfMap = sm->map(kIOMapWriteCombineCache); sm->release();
    }
    if (!fSurfMap) { PFBLOG("the console surface at 0x%llx would not map write-combined", (unsigned long long)fBase); return false; }
    // IOFramebuffer::start makes the framebuffer's controller only from a dependent ID that is already set
    // (IOFBController::copyController(kDepIDCreate)); without one the controller stays NULL and the first power-change
    // callout dereferences it (IOFramebuffer::powerStateWillChangeTo, panic 2026-10-20)
    setProperty("IOFBDependentID", 0x50485846ull << 32 | 1, 64);   // 'PHXF'
    setProperty("IOFBDependentIndex", 0ull, 32);
    // the backlight's handler comes first: IOGraphics checks for a "backlight" service once, when the framebuffer opens
    fMmio = fPCI->mapDeviceMemoryWithRegister(kIOPCIConfigBaseAddress5);
    if (fMmio && fMmio->getLength() < (kBlLock + kBlSeqs[1] + 1) * 4) OSSafeReleaseNULL(fMmio);
    if (PE_parse_boot_argn("-phxbllinear", arg, sizeof arg))
        __atomic_store_n(&gPhxBlGamma, 0, __ATOMIC_RELEASE);
    uint32_t bl = 0;
    const bool blReadable = backlightRead(&bl);
    const bool blDisabled = PE_parse_boot_argn("-phxbloff", arg, sizeof arg);
    // Item #38: adopt the live PWM level into the user target before the handler exists, so every later
    // transition restores the user's level rather than a quantised/dim reading. An unreadable or dark PWM
    // adopts the safe non-zero default; the write that reconciles a clamped/dark reading is suppressed
    // under -phxbloff. The diagnostic snapshot is copied here and published after fBlLock is dropped.
    fBlLock = IOLockAlloc();
    if (!fBlLock) PFBLOG("backlight: state lock unavailable, no brightness control");
    if (fBlLock) {
        IOLockLock(fBlLock);
        phx::backlight::Request adoptReq = fBlPower.adopt(bl, blReadable);
        if (blDisabled) adoptReq = phx::backlight::Request{};
        (void)applyBacklightLocked(adoptReq);
        const phx::backlight::Diag d = snapshotBacklightLocked();
        IOLockUnlock(fBlLock);
        publishBacklightDiag(d);
        PFBLOG("backlight: adopted user %u (readable %d, fallback %u)", d.userBrightness,
               blReadable ? 1 : 0, d.fallbackAdoptionCount);
    }
    if (blDisabled) PFBLOG("backlight: -phxbloff, no brightness control");
    else if (!fBlLock) PFBLOG("backlight: state lock unavailable, no brightness control");
    else if (!blReadable) PFBLOG("backlight: the PWM is not running (no MMIO view, or off), no brightness control");
    else if (!(fBacklight = phxBacklightCreate(this))) PFBLOG("backlight: the handler would not attach");
    else PFBLOG("backlight: PWM at %u of %u", bl, kBlMax);
    fHiRes = !((fWidth | fHeight) & 1) && !(fRowBytes & 3) && fRowBytes == v.v_rowBytes
        && hiResRequested();
    setProperty("PhxFBHiResModeFlag", fHiRes);
    fZcLock = IOLockAlloc();
    if (!fZcLock) {
        if (fBacklight) { fBacklight->detach(this); OSSafeReleaseNULL(fBacklight); }
        OSSafeReleaseNULL(fMmio); OSSafeReleaseNULL(fSurfMap);
        if (fBlLock) { IOLockFree(fBlLock); fBlLock = nullptr; }
        return false;
    }
    // A new instance never inherits a previous instance's disable proof.
    fZcHomeCoordinator.invalidate();
    fZcRetainedHomeAddr = 0;
    fZcRetainedHomeFmt = 0;
    zcPublishHomeRequest(fZcHomeCoordinator.request());
    // A fresh observation session per framebuffer start: the nonce binds a dump to this load, and a dump from an
    // earlier boot/load can never be read as this round's evidence. Disabled until the operator opts in.
    gZcObs.reset(phx::zcobs::sessionFrom(mach_absolute_time(), provider->getRegistryEntryID(),
                                         (uint64_t)(uintptr_t)this));
    zcObsPublish();
    uint32_t hwCurArg = 0;
    if (PE_parse_boot_argn("phxfbhwcursor", &hwCurArg, sizeof hwCurArg) && hwCurArg == 1)
        __atomic_store_n(&gPhxHwCursor, 1, __ATOMIC_RELEASE);
    // Item #47: resolve the initial 30-bit gate BEFORE IOFramebuffer::start queries the depth
    // table (getPixelFormats / maxDepthIndex). Precedence: an explicit boot-arg disable, then a
    // boot-arg enable, then the independent NVRAM variable phxfb-10bit. Fail closed to OFF.
    char tenBitFlag[8];
    uint32_t tenBitArg = 0;
    bool tenBitBootArgEnable = false, tenBitBootArgDisable = false;
    if (PE_parse_boot_argn("-phxfb10bit", tenBitFlag, sizeof tenBitFlag)) tenBitBootArgEnable = true;
    if (PE_parse_boot_argn("phxfb10bit", &tenBitArg, sizeof tenBitArg)) {
        // =1 enables. =0 is an explicit disable; a bare `phxfb10bit` (which parses as 0) also
        // fails closed here rather than being guessed on.
        if (tenBitArg == 1) tenBitBootArgEnable = true;
        else tenBitBootArgDisable = true;
    }
    const phx::fb10::GateDecision tenBitGate = phx::fb10::resolveBootGate(
        tenBitBootArgDisable, tenBitBootArgEnable, nvramTenBitGate());
    __atomic_store_n(&gPhx10Bit, tenBitGate.enabled ? 1 : 0, __ATOMIC_RELEASE);
    __atomic_store_n(&gPhx10BitSource, (int)tenBitGate.source, __ATOMIC_RELEASE);
    if (tenBitGate.enabled)
        PFBLOG("phxfb10bit: 30-bit SDR requested via %s (verified against the live DP stream before it is offered)",
               phx::fb10::gateSourceName(tenBitGate.source));
    // CRITICAL ORDER: measureRefresh() validates the detailed panel timing and is the ONLY
    // writer of fPanelTimingValid, which tenBitEligible() requires. IOFramebuffer::start()
    // queries getPixelFormats()/getInformationForDisplayMode() before returning, so measuring
    // afterwards would leave depth 1 ineligible for the whole first registration -- defeating a
    // boot-arg/NVRAM opt-in. It uses only fPCI/fWidth/fHeight (all live here) and releases its
    // temporary IOMemoryMap before returning, so running before IOFramebuffer::start() leaks
    // nothing even if the start later fails.
    // Item #81: resolve the panel's EDID physical size before IOFramebuffer::start() queries
    // getInformationForDisplayMode(). A panel whose EDID is only published by the IODisplay
    // child later is retried after the superclass start and from onDisplayAttached()/enableController().
    refreshPanelSizeFromEdid();
    measureRefresh();
    curInitBuffer();
    if (!IOFramebuffer::start(provider)) {
        curFreeBuffer();
        if (fZcLock) { IOLockLock(fZcLock); hiDpiQuiesceLocked(); IOLockUnlock(fZcLock); }
        if (fBacklight) { fBacklight->detach(this); OSSafeReleaseNULL(fBacklight); }
        IOLockFree(fZcLock); fZcLock = nullptr;
        if (fBlLock) { IOLockFree(fBlLock); fBlLock = nullptr; }
        OSSafeReleaseNULL(fMmio); OSSafeReleaseNULL(fSurfMap); return false; }
    fVa = IORangeAllocator::withRange(kVaSize - 1, PAGE_SIZE, 0, IORangeAllocator::kLocking);
    poolInit();
    refreshPanelSizeFromEdid();
    setProperty("built-in", kOSBooleanTrue);
    publishGamma(false);   // gate off: IOFBGammaWidth 8 / count 256 / entry 1, exactly origin/main
    setProperty("PhxFBWidth", fWidth, 32); setProperty("PhxFBHeight", fHeight, 32);   // the AGDC's panel timing reads these
    // measureRefresh() already ran before IOFramebuffer::start(); publish what it measured.
    setProperty("PhxFBDetailedTimingValid", fPanelTimingValid ? kOSBooleanTrue : kOSBooleanFalse);
    if (fPanelTimingValid) setProperty("PhxFBEstimatedPixelClock", fPanelTiming.pixelClock, 64);
    setProperty("PhxFBRefreshMilliHz", fRefreshMilliHz, 32);
    if (fHTotal) { setProperty("PhxFBHTotal", fHTotal, 32); setProperty("PhxFBVTotal", fVTotal, 32); }   // the AGDC's panel timing
    nanoseconds_to_absolutetime(fFrameNs, &gPhxFrameAbs);
    // Use the parallel KERNEL timer group without allowing callback reentry.
    // The private workloop gate also synchronizes timer retirement with its action.
    fVblWorkLoop = IOWorkLoop::workLoop();
    if (fVblWorkLoop) {
        fVblTimer = IOTimerEventSource::timerEventSource(
            kIOTimerEventSourceOptionsPriorityKernel, this, vblFire);
        if (!fVblTimer || fVblWorkLoop->addEventSource(fVblTimer) != kIOReturnSuccess) {
            OSSafeReleaseNULL(fVblTimer);
            OSSafeReleaseNULL(fVblWorkLoop);
        }
    }
    if (fVblTimer) {
        uint64_t d = 0;
        if (otgNextVblDeadline(false, d)) OSAddAtomic64(1, &gVblHwLocked);
        else clock_interval_to_deadline((uint32_t)(fFrameNs / 1000), kMicrosecondScale, &d);
        fVblNext = d;
        fVblTimer->wakeAtTime(d);
    }
    static IOPMPowerState states[2] = {
        { 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
        { 1, kIOPMDeviceUsable, kIOPMPowerOn, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0 },
    };
    registerPowerDriver(this, states, 2);
    phxHoldInit(this, kBootHoldSec);
    phxAgdcInstall();
    if (!gFbSysctl) { for (auto *o : kFbOids) sysctl_register_oid(o); gFbSysctl = true; }
    // The scaled transaction's release channel: #29 calls it after HOME is confirmed, naming only the lease. The
    // ring this framebuffer kept at handoff time names the head. Installed before the instance is published, so a
    // producer can never see an accepted lease with no way to give it back.
    phx::dcnzc::scaledRelease = &zcScaledReleaseThunk;
    fHiDpiTrial = hiDpiTrialRequested();
    if (fMmio) fScanout.wire(phx::hidpi::MmioOps{dcnMmioRead, dcnMmioWrite, fMmio},
                             phx::hidpi::scanout::Timing{dcnDelayUs, nullptr, 10000, 50000});
    fHiDpi.wire(&fScanout, &PhxAMDFB::hiDpiClock);
    // The scaled transaction re-points the cursor inside its own OTG-locked address switch (and
    // clears it before the native HOME), so no fetch ever sees a VA the live VMID cannot map.
    fScanout.setCursorProgram(&PhxAMDFB::curScaledProgramThunk, this);
    hiDpiTableInit();
    IOLockLock(fZcLock);
    if (fHiDpiTrial && kDcnScalerPathVerified && fHiDpi.ready()) {
        gHiDpiFb = this;
        phx::dcnzc::scaledResult = &PhxAMDFB::hiDpiResult;
        phx::dcnzc::scaledHandoff = phxHiDpiHandoff;
        fHiDpi.beginTrial();
        // The OS programs framebuffer-scaled detailed timings only for a framebuffer that
        // publishes kIOFBScalerInfoKey (IOGraphicsTypes.h: "will allow the OS to program
        // detailed timings that are scaled to a displays native resolution"). Without it
        // CoreDisplay composites at the raster, WindowServer keeps flipping raster-sized
        // IOSurfaces and the #29 scaled handoff never sees a frame. Advertise exactly the
        // proven backing (the DCN plan exists only for it); validateDetailedTiming refuses
        // every other scaled geometry so those modes stay on the compositor path.
        IODisplayScalerInformation scalerInfo{};
        scalerInfo.scalerFeatures = kIOScaleCanUpSamplePixels | kIOScaleCanDownSamplePixels |
                                    kIOScaleCanScaleInterlaced;   // 0xe
        scalerInfo.maxHorizontalPixels = phx::dcnzc::kHidpiBackingW;
        scalerInfo.maxVerticalPixels = phx::dcnzc::kHidpiBackingH;
        setProperty(kIOFBScalerInfoKey, &scalerInfo, sizeof(scalerInfo));
    }
    fHiDpi.setRelease(&PhxAMDFB::hiDpiRelease, this);
    IOLockUnlock(fZcLock);
    // Publish the startup mode (and the aperture it implies) before WindowServer's first query:
    // PhxAGDC reads these properties on every 0x921/0x711 call, and IOFramebuffer may fetch the
    // aperture before the first setDisplayMode.
    ensureModes();
    publishCurrentMode();
    // Cache the DCN register snapshot under fZcLock for the lock-free telemetry publication.
    IOLockLock(fZcLock);
    captureTenBitDcnLocked();
    IOLockUnlock(fZcLock);
    __atomic_store_n(&gPhxFbInstance, this, __ATOMIC_RELEASE);
    __atomic_store_n(&fStarted, true, __ATOMIC_RELEASE);
    publishTenBitState();
    publishDrrState();
    maybeSchedulePanelSizeNotify();
    maybeScheduleDrrNotify();
    // Layer 3: pair the teardown hold taken by stop(). On the first boot the engine is not
    // initialised yet (a no-op); after a stop/restart of the same kext instance it releases the
    // hold that kept the torn-down scanout safe. A fresh instance must not inherit it.
    if (phxAccelIopAsyncReady()) phxAccelIopAsyncResumeAll();
    phxfb_start_m2_poll();
    PFBLOG("panel published: %ux%u row %u at 0x%llx (vbl timer %s)", fWidth, fHeight, fRowBytes,
           (unsigned long long)fBase, fVblTimer ? "running" : "MISSING");
    return true;
}

void PhxAMDFB::stop(IOService *provider)
{
    phxfb_stop_m2_poll();
    __atomic_store_n(&fStopping, true, __ATOMIC_RELEASE);
    __atomic_store_n(&fStarted, false, __ATOMIC_RELEASE);
    // Layer 3: prove no asynchronous flip is in flight or can program before the scanout and
    // page tables below are torn down. No fZcLock is held here, so a bounded blocking drain is
    // safe; a timeout demotes the gate and leaves the entries fail-closed.
    if (phxAccelIopAsyncReady()) { phxAccelIopAsyncHoldAll(); (void)phxAccelIopAsyncDrainAll(); }
    if (phx::dcnzc::scaledRelease == &zcScaledReleaseThunk) phx::dcnzc::scaledRelease = nullptr;
    __atomic_store_n(&gPhxFbInstance, nullptr, __ATOMIC_RELEASE);
    gZcObs.enable(false);
    zcObsPublish();
    curDisableImmediate();
    // Close #29 admission while MMIO is still valid and fZcLock still serialises the whole
    // #30 producer domain. This drains an in-flight handoff: no callback can be inside the
    // adapter once quiesce returns, and HOME is confirmed before any root is freed.
    if (fZcLock) {
        IOLockLock(fZcLock);
        hiDpiQuiesceLocked();
        IOLockUnlock(fZcLock);
    }
    const IOReturn zcHomeResult = zcHome(true, phx::dcnzc::kHomeReasonStop);
    // The instance is going away: a terminal disable proof from it must not be
    // read as evidence for a later instance or a recovered rollback.
    zcInvalidateDisableProof();
    if (zcHomeResult == kIOReturnSuccess) {
        zcCleanupPageTables();
        curFreeBuffer();
        if (fZcPhysBuf) {
            fZcPhysBuf->complete();
            OSSafeReleaseNULL(fZcPhysBuf);
            fZcPhysPages = nullptr;
        }
        if (fZcScaledBuf) {
            fZcScaledBuf->complete();
            OSSafeReleaseNULL(fZcScaledBuf);
            fZcScaledTable = nullptr;
        }
    }
    if (fVblWorkLoop) {
        fVblWorkLoop->runAction(vblRetire, this);
        OSSafeReleaseNULL(fVblTimer);
        OSSafeReleaseNULL(fVblWorkLoop);
    }
    phxAgdcRemove();
    if (gFbSysctl) { for (auto *o : kFbOids) sysctl_unregister_oid(o); gFbSysctl = false; }
    gPhxFrameAbs = 0;
    if (fBacklight) { fBacklight->terminate(); OSSafeReleaseNULL(fBacklight); }
    OSSafeReleaseNULL(fMmio);
    // Item #38: no transition can race teardown after the state lock is freed (the handler and MMIO are gone).
    if (fBlLock) { IOLockFree(fBlLock); fBlLock = nullptr; }
    OSSafeReleaseNULL(fAliasMap);
    OSSafeReleaseNULL(fSurfMap);
    OSSafeReleaseNULL(fVa);
    poolFree();
    IOFramebuffer::stop(provider);
    if (zcHomeResult == kIOReturnSuccess && fZcLock) { IOLockFree(fZcLock); fZcLock = nullptr; }
}

static void zcPublishHomeRequest(const phx::dcnzc::HomeRequestSnapshot &s)
{
    const uint64_t seq = __atomic_load_n(&gZcHomePubSeq, __ATOMIC_RELAXED);
    __atomic_store_n(&gZcHomePubSeq, seq + 1, __ATOMIC_RELEASE);   // odd: a write is in progress
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    __builtin_memcpy(&gZcHomeRequestPub, &s, sizeof s);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    __atomic_store_n(&gZcHomePubSeq, seq + 2, __ATOMIC_RELEASE);   // even: coherent again
    const phx::dcnzc::HomeSnapshot &h = s.snapshot;
    gZcHomeRequestPubId = s.request;
    gZcHomeStatePub = static_cast<int>(s.state);
    gZcHomeSourcePub = static_cast<int>(s.source);
    gZcHomeEpochPub = h.epoch;
    gZcHomeOutcomePub = static_cast<int>(h.outcome);
    gZcHomeVmidPub = h.vmid;
    gZcHomeAddrMatchPub = (h.flags & phx::dcnzc::kHomeFlagAddressMatched) ? 1 : 0;
    gZcHomeObservedPub = static_cast<int>(h.homeObserved);
    gZcHomeTerminalPub = static_cast<int>(h.terminal);
    gZcHomeFlagsPub = static_cast<int>(h.flags);
}

// One coherent 80-byte read, independent of the framebuffer instance and
// fZcLock lifetime.  A writer that never finished is reported as "none", never
// as a torn proof.
static void zcReadHomeRequest(phx::dcnzc::HomeRequestSnapshot *out)
{
    if (!out) return;
    for (unsigned tries = 0; tries < 1024; ++tries) {
        const uint64_t a = __atomic_load_n(&gZcHomePubSeq, __ATOMIC_ACQUIRE);
        if (a & 1) continue;
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        __builtin_memcpy(out, &gZcHomeRequestPub, sizeof *out);
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        const uint64_t b = __atomic_load_n(&gZcHomePubSeq, __ATOMIC_ACQUIRE);
        if (a == b) return;
    }
    *out = phx::dcnzc::HomeRequestSnapshot{};
    out->state = phx::dcnzc::kHomeRequestNone;
    out->snapshot.vmid = UINT32_MAX;
}

static int phxfb_zc_home_snapshot_sysctl SYSCTL_HANDLER_ARGS
{
    phx::dcnzc::HomeRequestSnapshot snapshot{};
    zcReadHomeRequest(&snapshot);
    return sysctl_handle_opaque(oidp, &snapshot, sizeof(snapshot), req);
}

static int phxfb_zc_obs_sysctl SYSCTL_HANDLER_ARGS
{
    int value = gZcObs.enabled() ? 1 : 0;
    const int error = sysctl_handle_int(oidp, &value, 0, req);
    if (error || !req->newptr) return error;
    gZcObs.enable(value != 0);
    zcObsPublish();
    return 0;
}

static int phxfb_zc_obs_dump_sysctl SYSCTL_HANDLER_ARGS
{
    // A debug-only, bounded read: serialize readers around the static dump buffer and never hand out a torn
    // window. The recorder's own writer lock makes the copy coherent.
    if (__atomic_exchange_n(&gZcObsDumpBusy, 1u, __ATOMIC_ACQ_REL) != 0) return EBUSY;
    int rc = EBUSY;
    if (gZcObs.snapshot(&gZcObsDumpOut))
        rc = sysctl_handle_opaque(oidp, &gZcObsDumpOut, sizeof(gZcObsDumpOut), req);
    __atomic_store_n(&gZcObsDumpBusy, 0u, __ATOMIC_RELEASE);
    return rc;
}

static bool dcnMmioRead(void *ctx, uint32_t reg, uint32_t &value)
{
    IOMemoryMap *map = (IOMemoryMap *)ctx;
    if (!map || (uint64_t)(reg + 1) * 4 > map->getLength()) return false;
    const volatile uint32_t *r = (const volatile uint32_t *)map->getVirtualAddress();
    value = r[reg];
    return true;
}
static bool dcnMmioWrite(void *ctx, uint32_t reg, uint32_t value)
{
    IOMemoryMap *map = (IOMemoryMap *)ctx;
    if (!map || (uint64_t)(reg + 1) * 4 > map->getLength()) return false;
    volatile uint32_t *r = (volatile uint32_t *)map->getVirtualAddress();
    r[reg] = value;
    // Serialize the posted MMIO write before the next register read (matching zcWrite), so a
    // poll of a status bit never observes an earlier write still in flight.
    __asm__ __volatile__("mfence" ::: "memory");
    return true;
}
static void dcnDelayUs(void *, uint32_t us) { IODelay(us); }

// The supervised trial's opt-in, default off. Separate from mode publication: this admits a
// scaled frame onto the pipe, so it stays behind its own switch and a producer that exists.
static bool hiDpiTrialRequested()
{
    uint32_t bootArg = 0;
    if (PE_parse_boot_argn("phxfbhidpitrial", &bootArg, sizeof bootArg) && bootArg == 1) return true;
    IORegistryEntry *opts = IORegistryEntry::fromPath("/options", gIODTPlane);
    if (!opts) return false;
    OSObject *property = opts->copyProperty("phxfb-hidpitrial");
    opts->release();
    const auto *data = OSDynamicCast(OSData, property);
    const bool enabled = data && data->getLength() == 1 &&
        *static_cast<const uint8_t *>(data->getBytesNoCopy()) == '1';
    OSSafeReleaseNULL(property);
    return enabled;
}

// #30 calls this from zcHandOffScaledLocked with fZcLock held; teardown takes fZcLock
// exclusively around unpublishing and quiesce, so there is no separate entry lock and no
// lock inversion. The instance pointer is only read/written under that same domain.
static bool phxHiDpiHandoff(const phx::dcnzc::VerifiedBacking *backing, const uint64_t *pageTable,
                            uint32_t pageCount, uint32_t rasterW, uint32_t rasterH, bool planVerified)
{
    PhxAMDFB *fb = gHiDpiFb;
    return fb ? fb->hiDpiHandoff(backing, pageTable, pageCount, rasterW, rasterH, planVerified) : false;
}

static int phxfb_zerocopy_sysctl SYSCTL_HANDLER_ARGS
{
    int value = __atomic_load_n(&gPhxZeroCopy, __ATOMIC_ACQUIRE);
    const int error = sysctl_handle_int(oidp, &value, 0, req);
    if (error || !req->newptr) return error;
    const int normalized = value ? 1 : 0;
    const int policyError = phxAccelZcManualSet(PHX_ZC_LAYER2, value);
    if (policyError) return policyError;
    PhxAMDFB *fb = __atomic_load_n(&gPhxFbInstance, __ATOMIC_ACQUIRE);
    if (normalized) {
        if (fb) fb->zcEnableZeroCopy();
        else __atomic_store_n(&gPhxZeroCopy, 1, __ATOMIC_RELEASE);
    } else {
        // Layer 3: close the asynchronous gate first, then prove no worker can program a flip
        // before the zero-copy gate turns off and HOME is proven. Re-enabling zero-copy does not
        // silently re-enable the asynchronous path; that stays an explicit second opt-in.
        __atomic_store_n(&gPhxZcAsync, 0, __ATOMIC_RELEASE);
        if (phxAccelIopAsyncReady()) (void)phxAccelIopAsyncDrainAll();
        if (fb) (void)fb->zcDisableRequest();
        else __atomic_store_n(&gPhxZeroCopy, 0, __ATOMIC_RELEASE);
    }
    // With no framebuffer there is no HOME proof to publish; stop() already
    // invalidated the instance that owned the previous one.
    return 0;
}

// Item #47: debug.phxfb_10bit. The initial value is resolved at boot from the boot-arg /
// independent NVRAM gate (see start()), but the sysctl is live: enabling re-evaluates
// eligibility immediately and asks WindowServer to re-enumerate the depth table; disabling is
// refused with EBUSY while depth 1 is committed (the next setDisplayMode restores the pipe).
// EBUSY and never EAGAIN: XNU's sysctl_root() retries any handler that returns EAGAIN forever.
static int phxfb_10bit_sysctl SYSCTL_HANDLER_ARGS
{
    int value = __atomic_load_n(&gPhx10Bit, __ATOMIC_ACQUIRE);
    const int error = sysctl_handle_int(oidp, &value, 0, req);
    if (error || !req->newptr) return error;
    const int normalized = value ? 1 : 0;
    PhxAMDFB *fb = __atomic_load_n(&gPhxFbInstance, __ATOMIC_ACQUIRE);
    if (fb) {
        const int rc = fb->tenBitGateSet(normalized != 0);
        if (rc) return rc;
    } else {
        // No live framebuffer: keep the value for the next start to honour/observe.
        __atomic_store_n(&gPhx10Bit, normalized, __ATOMIC_RELEASE);
        __atomic_store_n(&gPhx10BitSource, (int)phx::fb10::kGateSysctl, __ATOMIC_RELEASE);
    }
    if (normalized)
        PFBLOG("debug.phxfb_10bit=1 -- 30-bit SDR offered when the live DP stream verifies 10bpc");
    else
        PFBLOG("debug.phxfb_10bit=0 -- 8-bit only");
    return 0;
}

// Item #81: debug.phxfb_drr. Default 0 keeps the legacy single-refresh mode table and writes no
// timing register. Enabling offers deterministic 60 Hz twins backed by OTG0 DRR vTotal switches;
// disabling is refused with EBUSY while a secondary-refresh mode is active. EBUSY, never EAGAIN.
static int phxfb_drr_sysctl SYSCTL_HANDLER_ARGS
{
    int value = __atomic_load_n(&gPhxDrr, __ATOMIC_ACQUIRE);
    const int error = sysctl_handle_int(oidp, &value, 0, req);
    if (error || !req->newptr) return error;
    const int normalized = value ? 1 : 0;
    PhxAMDFB *fb = __atomic_load_n(&gPhxFbInstance, __ATOMIC_ACQUIRE);
    if (fb) {
        const int rc = fb->drrGateSet(normalized != 0);
        if (rc) return rc;
    } else {
        // No live framebuffer: keep the value for the next start to honour/observe.
        __atomic_store_n(&gPhxDrr, normalized, __ATOMIC_RELEASE);
    }
    return 0;
}

// Item #47: read-only count of delivered depth-table refresh notifications. Proves in one
// command whether the driver actually reached WindowServer after a runtime gate toggle.
static int phxfb_10bit_notifies_sysctl SYSCTL_HANDLER_ARGS
{
    int value = (int)__atomic_load_n(&gPhx10BitNotifyCount, __ATOMIC_ACQUIRE);
    return sysctl_handle_int(oidp, &value, 0, req);
}

// Layer 3: debug.phxfb_zc_async. Closing the gate drains the worker before the write returns, so
// no asynchronous flip can be programmed after the disable. Enabling is the explicit operator
// override: it clears a fail-closed drain latch (and the drain refcount that latch stranded) but
// never releases a live power/mode hold. The worker re-reads all four gates before programming.
static int phxfb_zc_async_sysctl SYSCTL_HANDLER_ARGS
{
    int value = __atomic_load_n(&gPhxZcAsync, __ATOMIC_ACQUIRE);
    const int error = sysctl_handle_int(oidp, &value, 0, req);
    if (error || !req->newptr) return error;
    const int policyError = phxAccelZcManualSet(PHX_ZC_LAYER3, value);
    if (policyError) return policyError;
    if (value) {
        phxAccelIopAsyncClearFaultLatch();
        __atomic_store_n(&gPhxZcAsync, 1, __ATOMIC_RELEASE);
        PFBLOG("debug.phxfb_zc_async=1 -- PhxAMDFB zero-copy flips on the asynchronous worker (needs iop_async, iop_flip, phxfb_zerocopy)");
    } else {
        __atomic_store_n(&gPhxZcAsync, 0, __ATOMIC_RELEASE);
        if (phxAccelIopAsyncReady()) (void)phxAccelIopAsyncDrainAll();
        PFBLOG("debug.phxfb_zc_async=0 -- proven synchronous zero-copy path");
    }
    return 0;
}

static int phxfb_reprobe_sysctl SYSCTL_HANDLER_ARGS
{
    PhxAMDFB *fb = __atomic_load_n(&gPhxFbInstance, __ATOMIC_ACQUIRE);
    int value = fb ? (int)fb->activeRefreshMilliHz() : 0;
    const int error = sysctl_handle_int(oidp, &value, 0, req);
    if (error || !req->newptr) return error;
    if (!value) return 0;
    if (!fb) return ENXIO;
    return fb->reprobeRefresh();
}

static int phxfb_hwcursor_sysctl SYSCTL_HANDLER_ARGS
{
    int value = __atomic_load_n(&gPhxHwCursor, __ATOMIC_ACQUIRE);
    const int error = sysctl_handle_int(oidp, &value, 0, req);
    if (error || !req->newptr) return error;
    const int policyError = phxAccelZcManualSet(PHX_ZC_CURSOR, value);
    if (policyError) return policyError;
    const int normalized = value ? 1 : 0;
    __atomic_store_n(&gPhxHwCursor, normalized, __ATOMIC_RELEASE);
    // Retain the cached image on 1->0 and reprogram from it on 0->1, so the toggle is lossless
    // without waiting for WindowServer to resend the cursor. The gate itself is stored first;
    // hwCursorGateSet only acts on the hardware under fZcLock.
    if (PhxAMDFB *fb = __atomic_load_n(&gPhxFbInstance, __ATOMIC_ACQUIRE))
        fb->hwCursorGateSet(normalized != 0);
    PFBLOG("debug.phxfb_hwcursor=%d -- DCN hardware cursor %s", normalized,
           normalized ? "on (cached image programmed when zero-copy is armed)" : "off (image retained)");
    return 0;
}

static int phxfb_zc_policy_snapshot_sysctl SYSCTL_HANDLER_ARGS
{
    PhxAccelZcSnapshot snapshot{};
    phxAccelZcGetSnapshot(&snapshot);
    return SYSCTL_OUT(req, &snapshot, sizeof(snapshot));
}

static bool phxfb_copy_u32(IOService *service, const char *name, uint32_t *value) {
    if (!service || !name || !value) return false;
    OSObject *object = service->copyProperty(name);
    OSNumber *number = OSDynamicCast(OSNumber, object);
    const bool valid = number != nullptr;
    if (valid) *value = number->unsigned32BitValue();
    OSSafeReleaseNULL(object);
    return valid;
}

void phxfb_refresh_bringup_policy() {
    static volatile uint32_t refreshBusy = 0;
    if (!__sync_bool_compare_and_swap(&refreshBusy, 0, 1)) return;
    OSDictionary *matching = IOService::serviceMatching("PhxBringup");
    if (!matching) { __atomic_store_n(&refreshBusy, 0, __ATOMIC_RELEASE); return; }
    IOService *service = IOService::copyMatchingService(matching);
    matching->release();
    if (!service) { __atomic_store_n(&refreshBusy, 0, __ATOMIC_RELEASE); return; }
    uint32_t boot = 0, surface = 0, ringFaults = 0, sdmaFaults = 0;
    const bool complete = phxfb_copy_u32(service, "phx-boot-state", &boot) &&
                          phxfb_copy_u32(service, "phx-surfshare-ready", &surface) &&
                          phxfb_copy_u32(service, "phx-ring-faults", &ringFaults) &&
                          phxfb_copy_u32(service, "phx-sdma-faults", &sdmaFaults);
    service->release();
    if (!complete) { __atomic_store_n(&refreshBusy, 0, __ATOMIC_RELEASE); return; }
    // Any reported bring-up fault keeps the policy fail-closed. The counters
    // are monotonic for this boot, so a transient observation cannot clear a
    // latched failure on a later refresh.
    if (ringFaults || sdmaFaults) gPhxM2Fault = true;
    PhxAMDFB *currentFb = __atomic_load_n(&gPhxFbInstance, __ATOMIC_ACQUIRE);
    IOService *provider = currentFb ? currentFb->getProvider() : nullptr;
    OSObject *claimedObject = provider ? provider->copyProperty("nmxgpu-claimed") : nullptr;
    OSNumber *claimedNumber = OSDynamicCast(OSNumber, claimedObject);
    const bool claimed = claimedObject == kOSBooleanTrue ||
        (claimedNumber && claimedNumber->unsigned32BitValue() != 0);
    OSSafeReleaseNULL(claimedObject);
    phx::m2::Inputs armInputs{};
    armInputs.m2BootAllowed = __atomic_load_n(&gPhxM2BootMode, __ATOMIC_ACQUIRE) == static_cast<int>(phx::fb::M2BootMode::M2Default);
    armInputs.bringupBooted = boot == 2u;
    armInputs.bringupClaimed = claimed;
    armInputs.accelRegistered = phxAccelNmxRegistered();
    armInputs.framebufferReady = currentFb != nullptr;
    armInputs.holdActive = phxHoldIsActive();
    armInputs.faultObserved = gPhxM2Fault;
    armInputs.manualOverride = gPhxM2ManualOverride;
    armInputs.armCompleted = gPhxM2ArmCompleted;
    armInputs.armSucceeded = gPhxM2ArmSucceeded;
    const phx::m2::Action armAction = gPhxM2ArmPolicy.tick(armInputs);
    if (currentFb) currentFb->setProperty("phx-m2-auto-arm", gPhxM2ArmPolicy.status());
    if (armAction == phx::m2::Action::ArmM2) {
        // The helper uses the same state setters as the existing sysctls and
        // preserves the Z1/Z4 bridge, which is refreshed after this block.
        gPhxM2ArmSucceeded = phxAccelApplyM2Sequence() && phxAgdcAutoArm();
        if (gPhxM2ArmSucceeded) {
            // The audited order puts AGDC creation ahead of the final SSE and
            // VBL completion gates. This keeps the display machine visible
            // before copied-frame completion is enabled.
            phxAccelSetIopTuning(1, 1);
        }
        gPhxM2ArmCompleted = true;
        if (currentFb) currentFb->setProperty("phx-m2-auto-arm", gPhxM2ArmSucceeded ? "armed" : "failed");
    } else if (armAction == phx::m2::Action::ReleaseHold) {
        if (phxHoldAutoRelease() && currentFb) currentFb->setProperty("phx-m2-auto-arm", "hold-released");
    }
    PhxAccelZcInputs inputs{};
    inputs.surface_share_ready = surface;
    inputs.m2_active = boot == 2u;
    inputs.ring_fault_count = ringFaults;
    inputs.sdma_fault_count = sdmaFaults;
    inputs.display_ready = __atomic_load_n(&gPhxFbInstance, __ATOMIC_ACQUIRE) != nullptr;
    inputs.cursor_ready = inputs.display_ready;
    // Initialize the worker before evaluating Layer 3.  Waiting for ready here while
    // the worker itself is only initialized by an async submission creates a boot
    // circular dependency and leaves zc_async disabled forever.
    inputs.async_ready = phxAccelIopAsyncEnsureReady() ? 1u : 0u;
    const uint32_t mask = phxAccelZcUpdateInputs(&inputs);
    PhxAMDFB *fb = __atomic_load_n(&gPhxFbInstance, __ATOMIC_ACQUIRE);
    if (!fb) { __atomic_store_n(&refreshBusy, 0, __ATOMIC_RELEASE); return; }
    if ((mask & PHX_ZC_LAYER2) == 0u && __atomic_load_n(&gPhxZeroCopy, __ATOMIC_ACQUIRE))
        (void)fb->zcDisableRequest();
    if ((mask & PHX_ZC_LAYER2) != 0u && !__atomic_load_n(&gPhxZeroCopy, __ATOMIC_ACQUIRE))
        fb->zcEnableZeroCopy();
    __atomic_store_n(&gPhxZcAsync, (mask & PHX_ZC_LAYER3) != 0u, __ATOMIC_RELEASE);
    phxAccelApplyIopBridge(mask);
    if ((mask & PHX_ZC_CURSOR) == 0u && __atomic_load_n(&gPhxHwCursor, __ATOMIC_ACQUIRE))
        fb->hwCursorGateSet(false);
    else if ((mask & PHX_ZC_CURSOR) != 0u && !__atomic_load_n(&gPhxHwCursor, __ATOMIC_ACQUIRE)) {
        __atomic_store_n(&gPhxHwCursor, 1, __ATOMIC_RELEASE);
        fb->hwCursorGateSet(true);
    }
    __atomic_store_n(&refreshBusy, 0, __ATOMIC_RELEASE);
}

static void phxfb_m2_poll(thread_call_param_t, thread_call_param_t)
{
    __atomic_add_fetch(&gPhxM2PollBusy, 1, __ATOMIC_ACQ_REL);
    if (!gPhxM2PollStopping) {
        phxfb_refresh_bringup_policy();
        const phx::m2::State state = gPhxM2ArmPolicy.state();
        const bool terminal = state == phx::m2::State::HoldReleased ||
            state == phx::m2::State::Suppressed || state == phx::m2::State::LatchedFailed;
        const uint32_t interval = (!terminal && phxHoldIsActive()) ? 200u : 1000u;
        if (!gPhxM2PollStopping) {
            uint64_t deadline = 0;
            clock_interval_to_deadline(interval, kMillisecondScale, &deadline);
            thread_call_enter_delayed(gPhxM2PollCall, deadline);
        }
    }
    __atomic_sub_fetch(&gPhxM2PollBusy, 1, __ATOMIC_ACQ_REL);
}

static void phxfb_start_m2_poll()
{
    if (gPhxM2PollCall) return;
    gPhxM2PollStopping = false;
    gPhxM2PollCall = thread_call_allocate(phxfb_m2_poll, nullptr);
    if (!gPhxM2PollCall) return;
    uint64_t deadline = 0;
    clock_interval_to_deadline(100, kMillisecondScale, &deadline);
    thread_call_enter_delayed(gPhxM2PollCall, deadline);
}

static void phxfb_stop_m2_poll()
{
    __atomic_store_n(&gPhxM2PollStopping, true, __ATOMIC_RELEASE);
    if (!gPhxM2PollCall) return;
    thread_call_cancel(gPhxM2PollCall);
    while (__atomic_load_n(&gPhxM2PollBusy, __ATOMIC_ACQUIRE) != 0) IOSleep(1);
    thread_call_cancel(gPhxM2PollCall);
    thread_call_free(gPhxM2PollCall);
    gPhxM2PollCall = nullptr;
}

static int phxfb_m2_boot_mode_sysctl SYSCTL_HANDLER_ARGS
{
    int value = __atomic_load_n(&gPhxM2BootMode, __ATOMIC_ACQUIRE);
    return sysctl_handle_int(oidp, &value, 0, req);
}

extern "C" uint64_t phxFbHeadFrameAbs(unsigned head)
{
    if (head == 0) return gPhxFrameAbs;
    return head < kPhxHeads ? gPhxExtraFrameAbs[head] : 0;
}

extern "C" uint64_t phxFbHeadVblLastAbs(unsigned head)
{
    if (head == 0) return gPhxVblLastAbs;
    return head < kPhxHeads ? gPhxExtraVblLastAbs[head] : 0;
}

extern "C" uint64_t phxFbHeadVblSeq(unsigned head)
{
    if (head == 0) return __atomic_load_n(&gPhxVblSeq, __ATOMIC_ACQUIRE);
    return head < kPhxHeads ? __atomic_load_n(&gPhxExtraVblSeq[head], __ATOMIC_ACQUIRE) : 0;
}

extern "C" bool phxFbZeroCopyFlipPending(unsigned head)
{
    if (head != 0 || !__atomic_load_n(&gPhxZeroCopy, __ATOMIC_ACQUIRE)) return false;
    PhxAMDFB *fb = __atomic_load_n(&gPhxFbInstance, __ATOMIC_ACQUIRE);
    if (!fb || !fb->hubpZeroCopyFlipPending()) return false;
    OSAddAtomic64(1, &gVblHwHold);
    return true;
}
