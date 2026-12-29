//
//  phx_vcn_session.h — the hardware-independent half of a VCN 4.0.x decode session.
//
//  Builds the RDECODE messages and the unified-queue decode IBs for one H.264 or HEVC session exactly
//  as Mesa's ac_vcn_dec.c does for VCN >= 4.0.0 (AMD_IP_VCN_UNIFIED, AC_VIDEO_DEC_TIER2, unprotected,
//  no feedback buffer): the create IB, the decode IB of a picture, and the session-size arithmetic.
//  Everything that needs the device is behind Transport, so the whole layer runs on a fake in tests.
//
//  It does NOT: program registers, size the context buffer with the address library's surface
//  layout, parse bitstreams, or prove anything about real hardware. The destroy message is defined
//  by the firmware interface but Mesa never builds one for the unified queue (radv skips it because
//  build_destroy_cmd is NULL), so this layer only releases its own resources.
//
#pragma once

#include <stddef.h>
#include <stdint.h>

#include "../amd/phx_vcn_msg.h"

namespace phx_vcn {

enum class Codec : uint32_t { H264, Hevc, Vp9, Av1 };

// A decode surface (NV12: luma plane followed by UV) as the caller laid it out.
struct Surface {
    uint64_t lumaVa = 0;
    uint64_t chromaVa = 0;
    uint32_t lumaPitch = 0;        // bytes
    uint32_t chromaPitch = 0;      // bytes
    uint32_t alignedHeight = 0;    // surf_height of the address library
    uint32_t chromaAlignedHeight = 0; // UV plane surf_height (typically alignedHeight / 2 for NV12)
    uint32_t sliceSize = 0;        // surf_slice_size of the luma plane
    uint32_t totalSize = 0;       // total_size of the luma plane
    uint32_t chromaTotalSize = 0;  // total_size of the UV plane
    uint32_t swizzleMode = 0;      // gfx9 swizzle mode of the luma plane
    uint32_t tileSwizzle = 0;      // tile swizzle of the luma plane
    uint32_t chromaTileSwizzle = 0;
    uint64_t size() const { return static_cast<uint64_t>(totalSize) + chromaTotalSize; }
};

// What the device side has to provide. Every method is synchronous.
class Transport {
public:
    virtual ~Transport() = default;

    struct Buffer {
        uint64_t va = 0;      // GPU address
        uint8_t *cpu = nullptr;   // CPU mapping, valid until release()
        uint64_t size = 0;
        uint32_t handle = 0;  // opaque; 0 means "no buffer"
    };

    // Zero-initialized, GPU-visible memory. Returns a Buffer with handle 0 on failure.
    virtual Buffer allocate(uint64_t size, uint32_t alignment) = 0;
    virtual void release(const Buffer &b) = 0;

    // Flushes CPU writes in [buf + off, buf + off + len) so the next submit sees them.
    virtual void flushCpuWrites(const Buffer &buf, uint64_t off, uint64_t len) = 0;

    // Copies bytes the device wrote (typically the decoded target surface) back into buf.cpu
    // [off, off + len). Transports whose CPU pointer aliases the device memory need nothing and keep
    // the default no-op; a coherent all-MC arena transport issues the kernel's bounded read side.
    virtual int readback(const Buffer &buf, uint64_t off, uint64_t len) {
        (void)buf;
        (void)off;
        (void)len;
        return 0;
    }

    // Optional direct-to-destination readback target (zero-copy / no-shadow-buffer output path).
    // When armed by CvPixelBufferBackend for an eligible locked IOSurface / CVPixelBuffer,
    // Transport::readback() writes decoded luma/chroma bytes straight into these destination
    // pointers (bypassing the intermediate LiveBuffer::cpu shadow and the row-by-row copy loop).
    // Armed targets are single-frame, never owned by the transport, and always cleared by the
    // caller (and after consumption) before the destination is unlocked.
    struct DirectReadbackTarget {
        uint8_t *luma = nullptr;
        uint64_t lumaBytes = 0;
        uint8_t *chroma = nullptr;
        uint64_t chromaOffsetInSurface = 0;
        uint64_t chromaBytes = 0;
        bool contiguous = false;
        bool consumed = false;
        bool directBoZeroMemcpy = false;
    };

    virtual void armDirectReadback(DirectReadbackTarget *target) { (void)target; }
    virtual void clearDirectReadback() {}
    virtual bool supportsDirectReadback() const { return false; }

    // Borrowed single-frame source planes for a direct arena upload. The owner keeps them
    // locked until flushCpuWrites returns and clears the source on every exit path.
    struct DirectUploadSource {
        const uint8_t *luma = nullptr;
        uint64_t lumaBytes = 0;
        const uint8_t *chroma = nullptr;
        uint64_t chromaOffsetInSurface = 0;
        uint64_t chromaBytes = 0;
        bool contiguous = false;
        bool consumed = false;
    };
    virtual void armDirectUpload(DirectUploadSource *source) { (void)source; }
    virtual void clearDirectUpload() {}
    virtual bool supportsDirectUpload() const { return false; }

    // Submits the IB (little-endian dwords) to the decode ring. On success returns 0 and stores a
    // sequence number the transport will report complete exactly when this IB has retired.
    virtual int submit(const uint32_t *ib, uint32_t dwords, uint32_t &seqOut) = 0;

    // 1 when `seq` has retired, 0 when not yet, negative on a device error. A sequence number that
    // was never returned by submit() is refused.
    virtual int isComplete(uint32_t seq) = 0;

    // One last bounded wait, attempted only after the session's polling budget is spent, so a
    // wedged engine is captured by the kernel's own timeout diagnostics (register/ring dump and one
    // bounded recovery) instead of the client giving up silently. Transports without a kernel-side
    // wait keep the default: one more non-blocking poll. timeoutMs > 0.
    virtual int waitBounded(uint32_t seq, uint32_t timeoutMs) {
        (void)timeoutMs;
        return isComplete(seq);
    }

    // Monotonic milliseconds and a yield of (at least) `ms`. The session's wait budget is measured
    // with nowMs() across both, so polling time counts against it.
    virtual uint64_t nowMs() = 0;
    virtual void sleepMs(uint32_t ms) = 0;

    // Adaptive yield between completion polls (`attempt` starts at 0). Defaults to sleepMs(1) so
    // deterministic mock transports keep their exact fake-clock progression; real transports can
    // sleep sub-millisecond early to avoid macOS 1ms timer coalescing oversleep.
    virtual void pollYield(uint32_t attempt) {
        (void)attempt;
        sleepMs(1u);
    }
};

// Sizing that only depends on the stream parameters (Mesa ac_vcn_dec.c).
struct SessionParams {
    Codec codec = Codec::H264;
    uint32_t maxWidth = 0;
    uint32_t maxHeight = 0;
    uint32_t maxNumRef = 0;
    uint32_t streamHandle = 0;
    uint8_t maxBitDepth = 8;   // 8 or 10 (H.264 is 8 only)
    uint32_t av1Version = 1;   // RDECODE_AV1_VER_1 for VCN 4.0.2 (RDECODE_AV1_VER_1)
};

uint32_t sessionContextSize();               // RDECODE_SESSION_CONTEXT_SIZE
uint32_t hwContextSize(const SessionParams &p);   // calc_ctx_size_{avc,hevc}
constexpr uint32_t kMaxCreateCmdDwords = 64;    // dec->base.max_create_cmd_dw
constexpr uint32_t kMaxDecodeCmdDwords = 512;   // dec->base.max_decode_cmd_dw

// ---- command builders: pure functions over caller memory ----

// A picture to decode. The bitstream and target buffers are the caller's; the session supplies
// the embedded message buffer, the session context and the IT scaling table.
struct Picture {
    uint32_t width = 0;
    uint32_t height = 0;
    uint64_t bitstreamVa = 0;
    uint32_t bitstreamSize = 0;
    uint32_t curId = 0;                  // index into the DPB address table
    Surface target;                      // where the decoded picture is written
    const Surface *refs = nullptr;        // numRefs entries
    const uint32_t *refIds = nullptr;     // numRefs entries, indexes into the DPB table
    uint32_t numRefs = 0;
    // Codec message, already filled by the caller (from the bitstream parser).
    const phx_vcn_msg::MessageAvc *avc = nullptr;   // when codec == H264
    const phx_vcn_msg::MessageHevc *hevc = nullptr; // when codec == Hevc
    const phx_vcn_msg::MessageVp9 *vp9 = nullptr;   // when codec == Vp9
    const phx_vcn_msg::MessageAv1 *av1 = nullptr;   // when codec == Av1
    // IT scaling tables of this picture (rvcn_dec_avc_its_t / rvcn_dec_hevc_its_t), copied into the
    // embedded buffer. Required: Mesa copies the parser's lists here on every decode.
    const phx_vcn_msg::AvcIts *avcIts = nullptr;     // when codec == H264
    const phx_vcn_msg::HevcIts *hevcIts = nullptr;   // when codec == Hevc
    // VP9/AV1 replace the IT scaling table with a probability/segmentation buffer at the same
    // embedded offset. Absent means all-zero (Mesa zeroes the embedded buffer before building).
    const phx_vcn_msg::Vp9ProbsSegment *vp9Probs = nullptr;  // when codec == Vp9
    const phx_vcn_msg::Av1SegmentFg *av1SegmentFg = nullptr; // when codec == Av1
    uint32_t dpbArraySize = 0;   // ref_id_size: number of entries the DPB table holds (0..16 for AVC, 0..15 for HEVC)
    uint32_t lowLatency = 0;
};

// Result of building a command.
struct BuildResult {
    int32_t status = 0;        // 0 ok, negative errno
    uint32_t ibDwords = 0;     // dwords written to the IB
    uint32_t msgBytes = 0;     // bytes of the embedded buffer that carry the message
};

// One unified-queue IB for the decode engine: ac_vcn_sq_header, the decode-buffer package, the
// buffer commands, ac_vcn_sq_tail. `ib` holds at least maxDecodeCmdDwords() dwords.
// Writes the create message into `embedded` and builds the create IB.
BuildResult buildCreateCommand(const SessionParams &p, uint64_t sessionVa, uint64_t embeddedVa,
                               uint8_t *embedded, uint32_t embeddedBytes,
                               uint32_t *ib, uint32_t ibCapacityDwords);

// Writes the decode message (messages and IT table) into `embedded` (embeddedSize(p) bytes) and
// builds the decode IB. Refuses malformed input before touching `embedded` or `ib`.
BuildResult buildDecodeCommand(const SessionParams &p, const Picture &pic, uint64_t sessionVa,
                               uint64_t embeddedVa, uint8_t *embedded, uint32_t embeddedBytes,
                               uint32_t *ib, uint32_t ibCapacityDwords);

// The embedded buffer layout (Mesa get_embedded_size / vcn_build_decode_cmd).
constexpr uint32_t kEmbeddedHeaderBytes = 256;                    // header area
constexpr uint32_t kDrmMessagesBytes = 68 + 164;                   // drm + keyblob
constexpr uint32_t kMaxDpbSlots = 16;                              // dpbAddrLo[16]
uint32_t embeddedDecodeOffset();                                   // 256
uint32_t embeddedDpbOffset();                                      // 256 + 188 + 232
uint32_t embeddedCodecOffset();                                    // + 168
uint32_t embeddedItOffset(const SessionParams &p);                // align256(after the codec message)
uint32_t embeddedProbSize(const SessionParams &p);                // IT scaling / VP9 segment / AV1 segment+fg
uint32_t embeddedSize(const SessionParams &p);

// ---- the session ----

enum class SessionState : uint32_t { Empty, Created, Faulted };

// One decode session over a Transport. Not thread-safe; one picture at a time.
//
//   open()       allocates the three buffers and builds nothing
//   submitCreate()  submits the create IB once
//   decode()     builds, submits and waits for one picture
//   close()      waits (bounded) for the last submitted IB, then releases everything
//
// Any failure is sticky: the session stays usable for close() only.
class DecodeSession {
public:
    DecodeSession(Transport &t, uint32_t waitTimeoutMs) : transport_(t), waitTimeoutMs_(waitTimeoutMs) {}
    ~DecodeSession();

    // Returns 0 or a negative errno; on failure nothing is allocated.
    int open(const SessionParams &p);
    // Returns 0 or a negative errno.
    int submitCreate();
    // Returns 0 when the picture's IB has retired, a negative errno otherwise.
    int decode(const Picture &pic);
    // Returns 0 when every submitted IB has retired and the buffers are released; a negative
    // errno leaves the buffers allocated (the device may still read them) and the session Faulted.
    int close();

    SessionState sessionState() const { return state_; }
    const SessionParams &params() const { return params_; }
    int fault() const { return fault_; }
    uint32_t picturesDecoded() const { return pictures_; }

    uint64_t sessionVa() const { return session_.va; }
    uint64_t embeddedVa() const { return embedded_.va; }
    uint32_t itOffset() const { return embeddedItOffset(params_); }
    const Transport::Buffer &embeddedBuffer() const { return embedded_; }

private:
    int fail(int err);
    int waitSeq(uint32_t seq);
    void releaseAll();

    Transport &transport_;
    uint32_t waitTimeoutMs_;
    SessionParams params_{};
    SessionState state_ = SessionState::Empty;
    int fault_ = 0;
    uint32_t pictures_ = 0;
    uint32_t createSeq_ = 0;
    uint32_t lastSeq_ = 0;
    bool createSubmitted_ = false;
    bool createRetired_ = false;
    bool decodeSubmitted_ = false;
    Transport::Buffer session_{};
    Transport::Buffer embedded_{};
};
} // namespace phx_vcn
