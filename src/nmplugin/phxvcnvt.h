//
//  phxvcnvt.h — exported surface of libphxvcnvt.dylib.
//
//  NMXVT_Register is what the NVMTL bridge dlsyms. PhxVcnVtSetTestTransport and the diagnostics
//  are for the offline tests; VideoToolbox itself only sees the decoder object registered through
//  VTRegisterVideoDecoderWithInfo.
//
#pragma once

#include <CoreFoundation/CoreFoundation.h>
#include <CoreMedia/CoreMedia.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// The dylib is built with -fvisibility=hidden; these are its only exports.
#if defined(__GNUC__)
#define PHXVCNVT_EXPORT __attribute__((visibility("default")))
#else
#define PHXVCNVT_EXPORT
#endif

// Registers this decoder for 'avc1', 'avc3', 'hvc1', 'hev1', 'vp09' and 'av01' (VP9/AV1 can be
// disabled with PHXVCNVT_NO_VP9=1 / PHXVCNVT_NO_AV1=1). rating <= 0 means the default 1000. Returns
// 0 when every attempted registration succeeded, -ENOSYS when the private VT entry point is absent,
// or the first non-zero VT status. Calling it more than once re-registers with the same metadata.
PHXVCNVT_EXPORT int NMXVT_Register(int rating);

// 1 when the format description is a profile this decoder handles: H.264 Baseline/Main/High at
// 8-bit 4:2:0, HEVC Main/Main10, VP9 Profile 0/2 (8/10-bit 4:2:0) and AV1 Main (8/10-bit 4:2:0).
// Unsupported profiles return 0, and startSession declines so VideoToolbox can fall back. The
// factories cannot see the format; this runs in the decoder-init path instead.
PHXVCNVT_EXPORT int PhxVcnVtProfileSupported(CMFormatDescriptionRef fmt);

// 1 when a decode transport is available: one injected with PhxVcnVtSetTestTransport, or the
// production user client. Without one the factory declines (returns kVTCouldNotFindVideoDecoderErr)
// and VideoToolbox falls back. This is the fail-closed switch until the M2 VCN user client exists.
PHXVCNVT_EXPORT int PhxVcnVtDecoderAbiAvailable(void);

// The VTVideoDecoder create-instance function handed to VTRegisterVideoDecoderWithInfo and
// dlsym'd by the static CoreMedia plug-in bundle (PhxVcnVideoDecoder.bundle). It returns a real
// CMBaseObject; VTVideoDecoderRef is an opaque CMBaseObjectRef in the C surface.
PHXVCNVT_EXPORT int32_t PhxVcnVtCreateInstance(uint32_t codec, CFAllocatorRef allocator,
                                               void **instanceOut);

// Internal (not exported): optional codec kill switches and VP9/AV1 format-description parser
// shared between phxvcnvt.m and phxvcnvt_decoder.mm.
int PhxVcnVtVp9Disabled(void);
int PhxVcnVtAv1Disabled(void);
int PhxVcnVtVp9Av1FormatSupported(CMFormatDescriptionRef fmt);

// Tests only: inject a phx_vcn::VcnTransport implementation (null clears it). The decoder borrows
// it; the caller keeps it alive until every session created while it was injected is invalidated.
PHXVCNVT_EXPORT void PhxVcnVtSetTestTransport(void *transport);

// Tests only, NOT exported (the dylib is built with -fvisibility=hidden): inject a
// phx_vcn::vt::RealTransportOpener so the real decode path runs over a fake kernel. Source-linked
// test binaries call it directly. null clears it.
void PhxVcnVtSetTestRealOpener(void *opener);

// Factory invocation counters. codec is a four-character code, or 0 for all codecs.
PHXVCNVT_EXPORT uint32_t PhxVcnVtFactoryCalls(uint32_t codec);
PHXVCNVT_EXPORT uint32_t PhxVcnVtSupportedCodecCalls(void);
PHXVCNVT_EXPORT int PhxVcnVtIsRegistered(void);
PHXVCNVT_EXPORT const char *PhxVcnVtLastDeclineReason(void);
PHXVCNVT_EXPORT void PhxVcnVtResetDiagnostics(void);

// Number of live decoder CMBaseObjects. Tests assert it returns to 0 after VideoToolbox
// invalidates its sessions.
PHXVCNVT_EXPORT int PhxVcnVtLiveDecoderObjects(void);

// ---- VCN 4.0.2 VideoToolbox Hardware Encoder (Item #49) ----------------------------------------

// Registers VCN 4.0.2 H.264 ('avc1') and HEVC ('hvc1') hardware encoders via
// VTRegisterVideoEncoderWithInfo. Also exported under NVEncVT_Register for NVMTLDriver's existing
// encoder hook. Skips registration inside VTDecoderXPCService and, like upstream nvencvt.c,
// refuses registration from inside VTCompressionSessionCreate unless the exact process name is
// UURemoteServer (the UU host encoder late-mapping exception). The generic VTEncoderXPCService
// system service is not allow-listed because that process name does not identify its client.
// Returns 0 on success.
PHXVCNVT_EXPORT int NVEncVT_Register(int rating);

// 1 when an encode transport is available (test-injected phx_vcn::Transport or live kernel
// PhxBringup with PHXN_INFO_VCN and debug.phx_vcn_vt == 1). Fail-closed otherwise.
PHXVCNVT_EXPORT int PhxVcnVtEncoderAbiAvailable(void);

// The VTVideoEncoder create-instance function for the static CoreMedia encoder entries in
// PhxVcnVideoDecoder.bundle (CMClassID com.apple.videotoolbox.videoencoder). It creates the same
// H.264/HEVC VCN encoder object as NVEncVT_Register's dynamic factory, without requiring
// NVMTLDriver/libnmxvt to have loaded in the process first. Unknown codecs and an unavailable VCN
// transport fail closed with kVTCouldNotFindVideoEncoderErr so VideoToolbox can fall back safely.
PHXVCNVT_EXPORT int32_t PhxVcnVtCreateEncoderInstance(uint32_t codec, CFAllocatorRef allocator,
                                                      void **instanceOut);

// Tests only: inject a phx_vcn::Transport* for EncodeSession (null clears it).
PHXVCNVT_EXPORT void PhxVcnVtSetTestEncodeTransport(void *transport);

// Encoder diagnostics & live object counter.
PHXVCNVT_EXPORT uint32_t PhxVcnVtEncoderFactoryCalls(uint32_t codec);
PHXVCNVT_EXPORT int PhxVcnVtIsEncoderRegistered(void);
PHXVCNVT_EXPORT int PhxVcnVtLiveEncoderObjects(void);
PHXVCNVT_EXPORT void PhxVcnVtResetEncoderDiagnostics(void);

#ifdef __cplusplus
}
#endif
