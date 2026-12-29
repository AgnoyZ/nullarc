//
//  phx_vcn_userclient_transport.h — the real VCN 4.0.2 decode Transport over PhxBringup's
//  user client.
//
//  Implements phx_vcn::Transport (allocate/release/flush/submit/isComplete/nowMs/sleepMs) for the
//  existing H264Decoder / HevcDecoder / DecodeSession stack. The user client is reached through an
//  injectable UserClientOps seam: production uses IOKit (makeIOKitUserClientOps), tests drive a
//  deterministic in-process fake kernel.
//
//  Connection order is sandbox-safe: NMXAccel ('N48N') first, because VTDecoderXPCService's profile
//  admits (iokit-connection "IOAccelerator") and its IOAccelNMXNativeProxy forwards every selector
//  to the inner IOAccelPhxNativeClient; PhxBringup ('N48N') is the fallback for unsandboxed CLIs.
//
//  Address-space modes:
//    - PHXN_VCN_F_GPUVM_BO (Stage 2 dynamic): when the kernel advertises
//      PHXN_INFO_VCN_GPUVMB / grants PHXN_HELLO_F_VCN_GPUVMB and the user-space opt-out
//      NVMTL_VCN_GPUVM=0 is not set, every buffer is an independent kernel VCN GPUVM BO
//      (selector 130, mapped in the shared 4-level VCN page table at a kernel VA). CPU shadows
//      transfer through selector 131 with the same reusable Sys staging BO and one call per
//      32 MiB chunk. Encoder contexts (F_ENCODE) stay on the coherent path.
//    - PHXN_VCN_F_COHERENT_MC (Stage 6E): VCN_CTX CREATE returns a kernel-owned VRAM arena
//      (arena_va = MC base, arena_bytes = length, vmid 0). The transport sub-allocates every buffer
//      inside it, keeps a CPU staging shadow, uploads/reads it through selector 126
//      (PHXN_SEL_VCN_ARENA_IO, <= 1024 bytes per call) or, for anything larger than 1024 bytes,
//      through selector 127 (PHXN_SEL_VCN_BULK_IO, Stage 9A) with ONE reusable Sys BO staging buffer
//      and ONE cache drain per call, and submits ib_va = arena_va + ib_offset. A kernel that predates
//      127 answers BadArgument/Unsupported, which falls back to the 126 loop for the rest of the
//      connection.
//    - PHXN_VCN_F_GPUVM (legacy): every buffer is a BOCREATE/GEMVA/mapMemory BO in the client's
//      own GPUVM Space. Kept for compatibility; a pre-dynamic flag kernel falls back here from
//      coherent exactly as before.
//
//  Security invariants:
//    - never calls a DBG_* selector or PHXN_SEL_VCN_STAGE_FW (125);
//    - only BOCREATE (3), BOFREE (4), GEMVA (5), HELLO (0), QUERYINFO (1), the VCN selectors
//      120..124, in coherent mode only ARENA_IO (126) and BULK_IO (127), and in dynamic GPUVM
//      mode only BO (130) and BO_IO (131) are used;
//    - the ring, writeback word, firmware page and doorbell stay kernel-private (not mapped here);
//    - a fault quarantines every live buffer instead of freeing it while the GPU may still DMA.
//
//  A kernel that predates an additive flag (BadArgument/Unsupported, no handle) falls back as
//  follows: GPUVM_BO -> COHERENT_MC -> legacy GPUVM; COHERENT_MC -> legacy GPUVM (decode only);
//  NoResources and every runtime failure fail closed without retrying another mode.
//
#pragma once

#include <errno.h>
#include <stddef.h>
#include <stdint.h>

#include <memory>
#include <vector>

#include "phx_vcn_session.h"

// Defined in src/phxbringup/PhxNativeABI.h; forward-declared so this header stays light.
struct phxn_info;

namespace phx_vcn {

// Everything the kernel needs to create one VCN context.
struct UserClientConfig {
    uint32_t codecFourcc = 0;  // PHXN_VCN_CODEC_AVC1 | PHXN_VCN_CODEC_HVC1
    uint32_t codedWidth = 0;
    uint32_t codedHeight = 0;
    uint32_t bitDepth = 8;
    uint32_t dpbSlots = 16;
    uint32_t ringDwords = 0;   // 0 = kernel default
    uint32_t waitTimeoutMs = 2000;
    uint32_t flags = 1u;       // PHXN_VCN_F_GPUVM, F_COHERENT_MC or F_GPUVM_BO (+ F_ENCODE)
};

// The injectable IOKit seam. Every method returns an IOReturn-style int (0 = success).
class UserClientOps {
public:
    virtual ~UserClientOps() = default;

    // Open one candidate service of type 'N48N'. Only one service may be open at a time.
    virtual int openService(const char *serviceName, uint32_t userClientType) = 0;
    virtual void closeService() = 0;

    // IOConnectCallScalarMethod.
    virtual int callScalar(uint32_t selector, const uint64_t *in, uint32_t inCount, uint64_t *out,
                           uint32_t *outCount) = 0;

    // IOConnectCallStructMethod with an optional scalar-output tail (BOCREATE returns four).
    virtual int callStruct(uint32_t selector, const void *in, size_t inSize, void *out, size_t outSize,
                           uint64_t *scalarOut, uint32_t *scalarOutCount) = 0;

    // IOConnectCallMethod with a scalar input and a struct output. Used only for
    // PHXN_SEL_VCN_STATS (handle 0, device-wide) to read the additive VCN-TAKEOVER-06 GPUVM pool
    // budget. The default reports -ENOTSUP so an older seam falls back to the property query.
    virtual int callStructWithScalarInput(uint32_t selector, const uint64_t *scalarIn,
                                          uint32_t scalarInCount, void *out, size_t outSize) {
        (void)selector;
        (void)scalarIn;
        (void)scalarInCount;
        (void)out;
        (void)outSize;
        return -ENOTSUP;
    }

    // IOConnectMapMemory64 / IOConnectUnmapMemory64 with memoryType = BO handle.
    virtual int mapMemory(uint32_t handle, uint64_t size, void **address) = 0;
    virtual void unmapMemory(uint32_t handle, void *address, uint64_t size) = 0;

    // Fallback registry-property reads (IORegistry): the live coherent all-MC arena
    // budget ("phx-vcn-arena-pool-bytes", uint64 bytes) and the dynamic VCN GPUVM pool budget
    // ("phx-vcn-gpuvm-pool-bytes", uint64 bytes). Returns 0 when the property is absent or
    // unreadable, or when the seam does not implement the query; the caller then plans against
    // PHXN_VCN_MAX_MC_ARENA / the dynamic quotas. On a new kext the selector query below is
    // preferred, so a sandbox that denies iokit-get-properties (WebKit.GPU) never needs these.
    virtual uint64_t queryCoherentPoolBytes() { return 0; }
    virtual uint64_t queryGpuVmPoolBytes() { return 0; }
};

// Production IOKit implementation. Returns null off Apple platforms.
std::unique_ptr<UserClientOps> makeIOKitUserClientOps();

// VCN-TAKEOVER-06: reads the additive selector-based pool budgets from a connection that already
// completed HELLO with PHXN_HELLO_F_VCN and QUERYINFO. `info` is that QUERYINFO reply. Returns
// true when the kernel advertises PHXN_VCN_POOLS_ABI (phxn_info.reserved[1]); coherentOut is
// phxn_info.reserved[0] and gpuVmOut is phxn_vcn_stats_out.reserved from PHXN_SEL_VCN_STATS with
// handle 0 (0 = unavailable). Returns false for an older kext, whose reserved words are zero.
bool readSelectorPoolBudgets(UserClientOps &ops, const phxn_info &info, uint64_t *coherentOut,
                             uint64_t *gpuVmOut);
// Standalone selector-first query over a fresh connection (open NMXAccel/PhxBringup, HELLO,
// QUERYINFO, VCN_STATS). Returns false when the kernel predates PHXN_VCN_POOLS_ABI or the
// negotiation fails; the caller then falls back to the registry property seam.
bool querySelectorPoolBudgets(UserClientOps &ops, uint64_t *coherentOut, uint64_t *gpuVmOut);

// Best-effort read of the live VCN coherent arena pool budget. Prefers the additive selector
// path (VCN-TAKEOVER-06, no ioreg property read, so WebKit.GPU's (deny iokit-get-properties)
// cannot zero it); falls back to the IORegistry property on an older kext. Returns 0 when
// neither is readable (callers use their bounded default, PHXN_VCN_MAX_MC_ARENA).
uint64_t queryCoherentPoolBytes();
// The same query over a caller-supplied ops seam (tests).
uint64_t queryCoherentPoolBytesWith(UserClientOps &ops);
// Best-effort read of the dynamic VCN GPUVM pool budget (selector first, property fallback; 0 when
// neither is readable, which makes the planner plan against the dynamic quotas).
uint64_t queryGpuVmPoolBytes();
uint64_t queryGpuVmPoolBytesWith(UserClientOps &ops);
// User-space opt-out: NVMTL_VCN_GPUVM=0 or PHXVCNVT_NO_GPUVMB=1. Dynamic mode is also always
// subject to the kernel probes (HELLO/INFO PHXN_*_VCN_GPUVMB) and debug.phx_vcn_gpuvm.
bool gpuVmModeEnvAllowed();
// Lightweight capability probe: opens the service, sends HELLO requesting VCN + VCN_GPUVMB and
// QUERYINFO requiring PHXN_INFO_VCN_GPUVMB, reads the pool property when provided, then closes.
// Never creates a context. False on any older/gated kernel or probe failure.
bool probeUserClientGpuVmBo();
bool probeUserClientGpuVmBoWith(UserClientOps &ops, uint64_t *poolBytesOut = nullptr);

// One decode session's transport. Construct with the ops seam, then open() with the stream
// geometry. Not thread-safe; the decoder drives it from one thread.
class PhxBringupVcnTransport final : public Transport {
public:
    explicit PhxBringupVcnTransport(std::unique_ptr<UserClientOps> ops);
    ~PhxBringupVcnTransport() override;

    PhxBringupVcnTransport(const PhxBringupVcnTransport &) = delete;
    PhxBringupVcnTransport &operator=(const PhxBringupVcnTransport &) = delete;

    // Opens NMXAccel then PhxBringup, negotiates HELLO/QUERYINFO, creates one VCN context and one
    // IB buffer. Returns false, leaving nothing open, on any failure.
    bool open(const UserClientConfig &config);
    void close();

    bool isOpen() const { return open_; }
    int fault() const { return fault_; }
    uint32_t vmid() const { return vmid_; }
    uint32_t contextHandle() const { return contextHandle_; }
    const UserClientConfig &config() const { return config_; }
    // True after a successful coherent all-MC create; false for the GPUVM fallback/dynamic mode.
    bool coherentMc() const { return coherentMc_; }
    // True after a successful dynamic per-BO VCN GPUVM create (PHXN_VCN_F_GPUVM_BO, Stage 2).
    bool dynamicGpuVm() const { return dynamicBo_; }
    bool gpuVmBo() const { return dynamicBo_; }
    uint64_t arenaVa() const { return arenaVa_; }
    uint64_t arenaBytes() const { return arenaBytes_; }
    // True while bulk staging I/O is usable (coherent selector 127 or dynamic selector 131 with a
    // staging Sys BO that could be created). Diagnostic/tests only.
    bool bulkIoEnabled() const {
        return (coherentMc_ || dynamicBo_) && !bulkDisabled_ && staging_.handle != 0;
    }
    uint32_t stagingHandle() const { return staging_.handle; }
    uint64_t stagingBytes() const { return staging_.size; }
    // VCN-TAKEOVER-06: live VCN pool byte budgets cached at open(). selectorPoolBudgets() is true
    // when they came from PHXN_SEL_QUERYINFO / PHXN_SEL_VCN_STATS (new kext, no ioreg property
    // read); false when the registry-property fallback was used (older kext). 0 = unavailable.
    bool poolBudgetsFromSelector() const { return poolBudgetsFromSelector_; }
    uint64_t coherentPoolBytes() const { return coherentPoolBytes_; }
    uint64_t gpuVmPoolBytes() const { return gpuVmPoolBytes_; }

    // phx_vcn::Transport
    Buffer allocate(uint64_t size, uint32_t alignment) override;
    void release(const Buffer &b) override;
    void flushCpuWrites(const Buffer &buf, uint64_t off, uint64_t len) override;
    int readback(const Buffer &buf, uint64_t off, uint64_t len) override;
    void armDirectReadback(DirectReadbackTarget *target) override;
    void clearDirectReadback() override;
    bool supportsDirectReadback() const override { return true; }
    void armDirectUpload(DirectUploadSource *source) override;
    void clearDirectUpload() override;
    bool supportsDirectUpload() const override { return true; }
    int submit(const uint32_t *ib, uint32_t dwords, uint32_t &seqOut) override;
    int isComplete(uint32_t seq) override;
    // One bounded kernel-side wait, used by DecodeSession only once its userspace polling budget is
    // spent. With timeout_ms > 0 the kernel's own wait path runs its timeout diagnostics (VCN state
    // dump) and one bounded recovery instead of the client giving up silently.
    int waitBounded(uint32_t seq, uint32_t timeoutMs) override;
    uint64_t nowMs() override;
    void sleepMs(uint32_t ms) override;
    void pollYield(uint32_t attempt) override;

private:
    struct LiveBuffer {
        uint64_t va = 0;
        uint8_t *cpu = nullptr;
        uint64_t size = 0;
        uint32_t handle = 0;
        bool quarantined = false;
        // Coherent all-MC only: byte offset inside [arenaVa_, arenaVa_ + arenaBytes_).
        uint64_t arenaOffset = 0;
        // Dynamic GPUVM only: the connection-local VCN BO handle (selector 130/131).
        uint32_t vcnBoHandle = 0;
        bool dynamic = false;
    };

    // The coherent all-MC bulk path's one kernel Sys BO. It is outside the arena, never referenced by
    // an IB and never GEMVA-mapped: selector 127 resolves it by handle inside the kernel.
    struct StagingBo {
        uint32_t handle = 0;
        uint8_t *cpu = nullptr;
        uint64_t size = 0;
    };

    LiveBuffer *find(uint32_t handle);
    Buffer allocateInternal(uint64_t size, uint32_t alignment, bool executable);
    bool ensureIbBuffer(uint32_t bytes);
    // Dynamic GPUVM selector 130/131 helpers.
    int gpuVmIo(LiveBuffer &b, uint64_t off, uint64_t len, bool toVm);
    int gpuVmIoTo(LiveBuffer &b, uint64_t off, uint64_t len, uint8_t *dst);
    int gpuVmIoChunk(uint32_t boHandle, uint64_t boOffset, uint8_t *data, uint32_t bytes, bool toVm);
    int gpuVmFree(uint32_t boHandle);
    void quarantineAll();
    void releaseContext();
    void freeLive(LiveBuffer &b);
    // Coherent all-MC arena I/O. Transfers of <= PHXN_VCN_ARENA_IO_MAX bytes go inline through
    // selector 126; everything larger goes through selector 127 with the staging BO, falling back
    // to the 126 loop when the kernel does not speak 127.
    int arenaIo(LiveBuffer &b, uint64_t off, uint64_t len, bool toArena);
    int arenaIoFrom(LiveBuffer &b, uint64_t off, uint64_t len, const uint8_t *src);
    int arenaIoTo(LiveBuffer &b, uint64_t off, uint64_t len, uint8_t *dst);
    // Selector 126 only: one call, one drain per <= PHXN_VCN_ARENA_IO_MAX bytes.
    int arenaIoLoop(LiveBuffer &b, uint64_t off, uint64_t len, bool toArena,
                    uint8_t *dstOverride = nullptr);
    // Selector 126 one bounded call at absolute arena offset. Returns 0 or a negative errno.
    int arenaIoChunk(uint64_t arenaOffset, uint8_t *data, uint32_t bytes, bool toArena);
    // Selector 127 bulk path at an absolute arena offset. bytes <= staging BO size.
    // Returns 0, -EBUSY when the staging BO is unavailable, or a negative errno.
    int arenaBulk(LiveBuffer &b, uint64_t off, uint64_t len, bool toArena,
                  uint8_t *dstOverride = nullptr);
    // Selector 127 one call. Returns 0, kBulkUnsupported when 127 is absent, or a negative errno.
    int bulkChunk(uint64_t arenaOffset, uint8_t *data, uint32_t bytes, bool toArena);
    // One reusable CPU-mapped Sys BO (BOCREATE + mapMemory), sized on demand. Returns false and
    // leaves no BO behind on failure.
    bool ensureStaging(uint64_t needBytes);
    void freeStaging();
    // isComplete with an explicit kernel timeout (0 = non-blocking poll).
    int waitOnce(uint32_t seq, uint32_t timeoutMs);

    std::unique_ptr<UserClientOps> ops_;
    bool open_ = false;
    bool contextOpen_ = false;
    int fault_ = 0;
    UserClientConfig config_{};
    uint32_t contextHandle_ = 0;
    uint32_t vmid_ = 0;
    uint64_t arenaVa_ = 0;
    uint64_t nextVa_ = 0;
    uint64_t arenaBytes_ = 0;
    // Coherent all-MC mode: arena byte cursor and synthetic handle space (no kernel BOs exist).
    bool coherentMc_ = false;
    // Dynamic per-BO VCN GPUVM mode (Stage 2): handles/VA come from selector 130.
    bool dynamicBo_ = false;
    bool bulkDisabled_ = false;   // coherent selector 126 only: 127 absent, or staging BO unavailable
    bool poolBudgetsFromSelector_ = false;
    uint64_t coherentPoolBytes_ = 0;
    uint64_t gpuVmPoolBytes_ = 0;
    StagingBo staging_{};
    uint64_t arenaCursor_ = 0;
    uint32_t nextSyntheticHandle_ = 0x40000000u;
    std::vector<LiveBuffer> buffers_;
    Buffer ib_{};
    // Borrowed single-frame direct-output target armed by CvPixelBufferBackend; never owned here.
    DirectReadbackTarget *directTarget_ = nullptr;
    DirectUploadSource *directUpload_ = nullptr;
};

// NVMTL_VCNVT=1 (canonical) or legacy NVMTL_VCN_VT=1 / NMXVT=1 / PHXVCNVT_REAL=1 enables the
// production path; an explicit 0 at the highest-priority set spelling disables it. Reads the environment once.
bool realModeEnabled();

// Opens, negotiates HELLO + QUERYINFO and closes immediately; never creates a VCN context. True
// only when the gate is on, HELLO granted PHXN_HELLO_F_VCN, the kernel advertises PHXN_INFO_VCN
// and phxn_info.reserved[3] == PHXN_VCN_ABI.
bool probeUserClientAbi();

// Probe over a caller-supplied ops seam (tests). Production path: probeUserClientAbi().
bool probeUserClientAbiWith(UserClientOps &ops);

// Production helper: builds IOKit ops and an open transport, or null.
std::unique_ptr<Transport> openRealTransport(const UserClientConfig &config);

} // namespace phx_vcn
