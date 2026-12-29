//
//  test_phx_vcn_userclient_transport.cpp — ASan/UBSan tests for the real VCN decode transport.
//
//  Drives PhxBringupVcnTransport through the shared deterministic fake kernel (FakeOps). Covers the
//  sandbox-safe connection order, HELLO/QUERYINFO negotiation, the full BO/context/submit/wait
//  lifecycle, timeout quarantine and teardown, and a source scan that proves no DBG_* selector or
//  STAGE_FW is ever referenced.
//
#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <algorithm>
#include <memory>
#include <string>
#include <vector>

#include "phx_vcn_fake_kernel.h"
#include "vcn/phx_vcn_coherent_arena.h"
#include "vcn/phx_vcn_gpuvm_budget.h"
#include "vcn/phx_vcn_ring_transport.h"

using namespace phx_vcn;
using namespace phx_vcn_fake;

namespace {

UserClientConfig makeConfig() {
    UserClientConfig c{};
    c.codecFourcc = PHXN_VCN_CODEC_HVC1;
    c.codedWidth = 640;
    c.codedHeight = 360;
    c.bitDepth = 8;
    c.dpbSlots = 16;
    c.waitTimeoutMs = 2000;
    c.flags = PHXN_VCN_F_GPUVM;
    return c;
}

void testFallbackOrder() {
    // NMXAccel absent (kIOReturnNotFound) -> PhxBringup fallback succeeds.
    {
        FakeKernel kernel;
        kernel.available.erase("NMXAccel");
        PhxBringupVcnTransport transport(std::make_unique<FakeOps>(kernel));
        assert(transport.open(makeConfig()));
        assert(kernel.openedService == "PhxBringup");
        assert(kernel.attemptedServices.size() == 2);
        assert(kernel.attemptedServices[0] == "NMXAccel");
        assert(kernel.attemptedServices[1] == "PhxBringup");
        assert(transport.contextHandle() == 1);
        assert(transport.vmid() == PHXN_VMID);
        transport.close();
        assert(kernel.freedHandles.empty());
        freeKernel(kernel);
    }
    // NMXAccel present in I/O Registry but returns kIOReturnNotPermitted -> fail closed cleanly
    // without falling through to a doomed PhxBringup open that spams sandbox denials (Item 130).
    {
        FakeKernel kernel;
        kernel.deny.insert("NMXAccel");
        PhxBringupVcnTransport transport(std::make_unique<FakeOps>(kernel));
        assert(!transport.open(makeConfig()));
        assert(!transport.isOpen());
        assert(kernel.openedService.empty());
        assert(kernel.attemptedServices.size() == 1);
        assert(kernel.attemptedServices[0] == "NMXAccel");
        freeKernel(kernel);
    }
    // PhxBringup denied while NMXAccel succeeds -> NMXAccel wins without touching PhxBringup.
    {
        FakeKernel kernel;
        kernel.deny.insert("PhxBringup");
        PhxBringupVcnTransport transport(std::make_unique<FakeOps>(kernel));
        assert(transport.open(makeConfig()));
        assert(kernel.openedService == "NMXAccel");
        assert(kernel.attemptedServices.size() == 1);
        assert(kernel.attemptedServices[0] == "NMXAccel");
        transport.close();
        freeKernel(kernel);
    }
    // Both absent -> fail closed, nothing leaks.
    {
        FakeKernel kernel;
        kernel.available.clear();
        PhxBringupVcnTransport transport(std::make_unique<FakeOps>(kernel));
        assert(!transport.open(makeConfig()));
        assert(!transport.isOpen());
        freeKernel(kernel);
    }
}

void testGateOffFailsClosed() {
    FakeKernel kernel;
    kernel.advertiseVcn = false;
    PhxBringupVcnTransport transport(std::make_unique<FakeOps>(kernel));
    assert(!transport.open(makeConfig()));
    assert(!transport.isOpen());
    // VCN_CTX must not be attempted when QUERYINFO does not advertise VCN.
    for (uint32_t selector : kernel.selectors)
        assert(selector != PHXN_SEL_VCN_CTX);
    freeKernel(kernel);
}

void testFullLifecycle() {
    FakeKernel kernel;
    kernel.autoComplete = false;
    PhxBringupVcnTransport transport(std::make_unique<FakeOps>(kernel));
    assert(transport.open(makeConfig()));

    Transport::Buffer a = transport.allocate(4096, 4096);
    Transport::Buffer b = transport.allocate(8192, 4096);
    assert(a.handle != 0 && b.handle != 0);
    assert(a.handle != b.handle);
    assert(a.va != b.va && (a.va & 4095u) == 0 && (b.va & 4095u) == 0);
    assert(a.cpu && b.cpu);
    memset(a.cpu, 0xAB, static_cast<size_t>(a.size));
    transport.flushCpuWrites(a, 0, a.size);

    const uint32_t ib[4] = {0x11111111u, 0x22222222u, 0x33333333u, 0x44444444u};
    uint32_t seq = 0;
    assert(transport.submit(ib, 4, seq) == 0);
    assert(seq != 0);
    // The kernel receives the 4-dword unified-queue signature ahead of the payload.
    assert(kernel.lastIb.size() == 8);
    assert(kernel.lastIb[0] == 0x00000010u);
    assert(kernel.lastIb[1] == 0x30000002u);
    uint32_t checksum = 0;
    for (uint32_t word : ib)
        checksum += word;
    assert(kernel.lastIb[2] == checksum);
    assert(kernel.lastIb[3] == 4u);
    assert(kernel.lastIb[4] == ib[0] && kernel.lastIb[7] == ib[3]);

    // Every mapping, including the IB's, carries the required GPUVM permission bits.
    const uint32_t required = PHX_AMDGPU_VM_PAGE_READABLE | PHX_AMDGPU_VM_PAGE_WRITEABLE |
                              PHX_AMDGPU_VM_PAGE_EXECUTABLE;
    assert(!kernel.buffers.empty());
    for (const auto &entry : kernel.buffers)
        assert((entry.second.mapFlags & required) == required);

    // Deferred completion: first poll is pending, then the device retires it.
    assert(transport.isComplete(seq) == 0);
    kernel.completeAll();
    assert(transport.isComplete(seq) == 1);

    const size_t freedBefore = kernel.freedHandles.size();
    transport.release(a);
    transport.release(b);
    assert(kernel.freedHandles.size() == freedBefore + 2);

    transport.close();
    assert(kernel.contextHandle == 0);
    assert(kernel.liveContexts == 0);
    assert(kernel.openedService.empty());
    freeKernel(kernel);
}

// Coherent all-MC: the context owns one kernel VRAM arena, every buffer is sub-allocated inside it
// and selector 126 carries the staging shadow. No BOCREATE/GEMVA/mmap is ever issued.
void testCoherentArenaPath() {
    FakeKernel kernel;
    kernel.autoComplete = false;
    PhxBringupVcnTransport transport(std::make_unique<FakeOps>(kernel));

    UserClientConfig config = makeConfig();
    config.flags = PHXN_VCN_F_COHERENT_MC;
    assert(transport.open(config));
    assert(transport.coherentMc());
    assert(transport.vmid() == 0);
    assert(transport.arenaVa() != 0 && transport.arenaBytes() > 0);
    assert(transport.arenaVa() == kernel.arenaVa);
    assert(transport.arenaBytes() == kernel.arenaBytes);

    // Sequential sub-allocation: the first buffer sits at the arena base, the second page-aligned
    // after it, and every address is arenaVa + offset.
    Transport::Buffer a = transport.allocate(3000, 4096);
    Transport::Buffer b = transport.allocate(5000, 4096);
    assert(a.handle != 0 && b.handle != 0 && a.handle != b.handle);
    assert(a.va == transport.arenaVa());
    assert(b.va == transport.arenaVa() + 4096ull);
    assert(a.cpu && b.cpu);
    assert(a.size == 4096u && b.size == 8192u);

    // A tiny (<= 1024 B) upload stays inline on selector 126: no staging BO, one call.
    memset(a.cpu, 0xAB, static_cast<size_t>(a.size));
    transport.flushCpuWrites(a, 0, PHXN_VCN_ARENA_IO_MAX);
    assert(kernel.arenaIoChunks.size() == 1);
    assert(kernel.arenaIoChunks[0] == PHXN_VCN_ARENA_IO_MAX);
    assert(kernel.bulkIos.empty());
    assert(kernel.buffers.empty());   // no BO was needed for the inline write

    // Everything larger than 1024 B goes through ONE selector-127 BO_TO_ARENA call: the remaining
    // 3 KiB of `a` is a single bulk copy with one drain, no 126 call.
    transport.flushCpuWrites(a, PHXN_VCN_ARENA_IO_MAX, a.size - PHXN_VCN_ARENA_IO_MAX);
    assert(kernel.arenaIoChunks.size() == 1);
    assert(kernel.bulkIos.size() == 1);
    assert(kernel.bulkIos[0].op == PHXN_VCN_BULK_BO_TO_ARENA);
    assert(kernel.bulkIos[0].bytes == a.size - PHXN_VCN_ARENA_IO_MAX);
    assert(kernel.bulkIos[0].arenaOffset == PHXN_VCN_ARENA_IO_MAX);
    for (size_t i = 0; i < static_cast<size_t>(a.size); i++)
        assert(kernel.arena[i] == 0xAB);
    // The bulk path created exactly one kernel Sys BO (the staging buffer) and no GPU VA mapping.
    assert(kernel.buffers.size() == 1);
    assert(transport.stagingHandle() != 0 && transport.stagingBytes() >= (4u << 20));
    assert(transport.bulkIoEnabled());

    // Stand in for the GPU writing a surface, then pull it back in one ARENA_TO_BO call.
    const uint64_t bOffset = static_cast<uint64_t>(b.va - transport.arenaVa());
    memset(kernel.arena.data() + bOffset, 0xCD, static_cast<size_t>(b.size));
    const size_t chunksBeforeRead = kernel.arenaIoChunks.size();
    assert(transport.readback(b, 0, b.size) == 0);
    assert(kernel.arenaIoChunks.size() == chunksBeforeRead);   // no 1024-B loop at all
    assert(kernel.bulkIos.size() == 2);
    assert(kernel.bulkIos[1].op == PHXN_VCN_BULK_ARENA_TO_BO);
    assert(kernel.bulkIos[1].bytes == b.size);
    assert(kernel.bulkIos[1].arenaOffset == bOffset);
    for (size_t i = 0; i < static_cast<size_t>(b.size); i++)
        assert(b.cpu[i] == 0xCD);

    // Submit: the IB lives in the arena and is uploaded, so the kernel fetches arena MC bytes.
    const uint32_t ib[4] = {0x11111111u, 0x22222222u, 0x33333333u, 0x44444444u};
    uint32_t seq = 0;
    assert(transport.submit(ib, 4, seq) == 0);
    assert(seq != 0);
    assert(kernel.lastIb.size() == 8);
    assert(kernel.lastIb[0] == 0x00000010u && kernel.lastIb[1] == 0x30000002u);
    assert(kernel.lastIb[4] == ib[0] && kernel.lastIb[7] == ib[3]);
    assert(transport.isComplete(seq) == 0);
    kernel.completeAll();
    assert(transport.isComplete(seq) == 1);

    // Coherent mode uses the arena and the ONE staging Sys BO; no GPU VA mapping, ever.
    const auto has = [&](uint32_t selector) {
        return std::find(kernel.selectors.begin(), kernel.selectors.end(), selector) !=
               kernel.selectors.end();
    };
    assert(has(PHXN_SEL_VCN_ARENA_IO));
    assert(has(PHXN_SEL_VCN_BULK_IO));
    assert(has(PHXN_SEL_BOCREATE));   // only the staging BO
    assert(!has(PHXN_SEL_GEMVA));
    assert(kernel.buffers.size() == 1);

    const uint32_t staging = transport.stagingHandle();
    assert(staging != 0);
    transport.close();
    assert(kernel.contextHandle == 0);
    assert(kernel.liveContexts == 0);
    assert(kernel.arena.empty());
    // No leak: the staging BO was unmapped and freed by close().
    assert(std::find(kernel.freedHandles.begin(), kernel.freedHandles.end(), staging) !=
           kernel.freedHandles.end());
    for (const auto &entry : kernel.buffers)
        assert(!entry.second.live);
    freeKernel(kernel);
}

void testDirectUploadPreservesShadowAndUploadsArena() {
    for (bool bulk : {true, false}) {
        FakeKernel kernel;
        kernel.bulkUnsupported = !bulk;
        PhxBringupVcnTransport transport(std::make_unique<FakeOps>(kernel));
        UserClientConfig config = makeConfig();
        config.flags = PHXN_VCN_F_COHERENT_MC;
        assert(transport.open(config));
        Transport::Buffer buffer = transport.allocate(8192, 4096);
        memset(buffer.cpu, 0xA5, static_cast<size_t>(buffer.size));
        std::vector<uint8_t> contiguous(4096u, 0x31u);
        Transport::DirectUploadSource source{};
        source.luma = contiguous.data();
        source.lumaBytes = 2048u;
        source.chroma = contiguous.data() + 2048u;
        source.chromaOffsetInSurface = 2048u;
        source.chromaBytes = 2048u;
        source.contiguous = true;
        transport.armDirectUpload(&source);
        transport.flushCpuWrites(buffer, 0, 4096u);
        assert(source.consumed);
        assert(std::all_of(kernel.arena.begin(), kernel.arena.begin() + 4096,
                           [](uint8_t b) { return b == 0x31u; }));
        assert(std::all_of(buffer.cpu, buffer.cpu + buffer.size, [](uint8_t b) { return b == 0xA5u; }));

        std::vector<uint8_t> luma(2048u, 0x42u);
        std::vector<uint8_t> chroma(1024u, 0x73u);
        source = {};
        source.luma = luma.data();
        source.lumaBytes = luma.size();
        source.chroma = chroma.data();
        source.chromaOffsetInSurface = 2048u;
        source.chromaBytes = chroma.size();
        transport.armDirectUpload(&source);
        transport.flushCpuWrites(buffer, 0, 4096u);
        assert(source.consumed);
        assert(std::all_of(kernel.arena.begin(), kernel.arena.begin() + 2048,
                           [](uint8_t b) { return b == 0x42u; }));
        assert(std::all_of(kernel.arena.begin() + 2048, kernel.arena.begin() + 3072,
                           [](uint8_t b) { return b == 0x73u; }));
        assert(std::all_of(buffer.cpu, buffer.cpu + buffer.size, [](uint8_t b) { return b == 0xA5u; }));
        if (bulk)
            assert(!kernel.bulkIos.empty());
        else
            assert(!kernel.arenaIoChunks.empty());
        transport.release(buffer);
        transport.close();
        freeKernel(kernel);
    }
}

// A full 1080p NV12 surface (3,110,400 B) is the Stage 9B target: one selector-127 upload, one
// selector-127 readback, zero selector-126 calls, every byte bit-exact, and the staging BO freed on
// close(). This is the path that replaces ~3,264 syscalls + HDP flushes per frame with one each.
void testBulkCoherentFrameTransfer() {
    FakeKernel kernel;
    PhxBringupVcnTransport transport(std::make_unique<FakeOps>(kernel));

    UserClientConfig config = makeConfig();
    config.codecFourcc = PHXN_VCN_CODEC_AVC1;
    config.codedWidth = 1920;
    config.codedHeight = 1080;
    config.bitDepth = 8;
    config.dpbSlots = phx_vcn::coherentDpbSlotsForStream(PHXN_VCN_CODEC_AVC1, 1920, 1080, 8, 4);
    config.ringDwords = phx_vcn::kCoherentArenaRingDwords;
    config.flags = PHXN_VCN_F_COHERENT_MC;
    assert(config.dpbSlots != 0);
    assert(transport.open(config));
    assert(transport.coherentMc());

    const uint64_t frameBytes = 1920ull * 1080ull * 3ull / 2ull;   // 3,110,400 B
    Transport::Buffer frame = transport.allocate(frameBytes, 256);
    assert(frame.handle != 0 && frame.cpu);
    assert(frame.size >= frameBytes);
    for (uint64_t i = 0; i < frame.size; i++)
        frame.cpu[i] = static_cast<uint8_t>((i * 37u + 11u) & 0xffu);

    const size_t chunksBefore = kernel.arenaIoChunks.size();
    transport.flushCpuWrites(frame, 0, frame.size);
    assert(kernel.arenaIoChunks.size() == chunksBefore);   // 0 selector-126 calls
    assert(kernel.bulkIos.size() == 1);
    const uint64_t frameOffset = frame.va - transport.arenaVa();
    assert(kernel.bulkIos[0].op == PHXN_VCN_BULK_BO_TO_ARENA);
    assert(kernel.bulkIos[0].bytes == frame.size);
    assert(kernel.bulkIos[0].arenaOffset == frameOffset);
    assert(kernel.bulkIos[0].boOffset == 0);
    for (uint64_t i = 0; i < frame.size; i++)
        assert(kernel.arena[frameOffset + i] ==
               static_cast<uint8_t>((i * 37u + 11u) & 0xffu));

    // The GPU's decoded output, pulled back in one call.
    for (uint64_t i = 0; i < frame.size; i++)
        kernel.arena[frameOffset + i] = static_cast<uint8_t>((i * 131u + 7u) & 0xffu);
    const size_t chunksBeforeRead = kernel.arenaIoChunks.size();
    assert(transport.readback(frame, 0, frame.size) == 0);
    assert(kernel.arenaIoChunks.size() == chunksBeforeRead);   // still no 126 loop
    assert(kernel.bulkIos.size() == 2);
    assert(kernel.bulkIos[1].op == PHXN_VCN_BULK_ARENA_TO_BO);
    assert(kernel.bulkIos[1].bytes == frame.size);
    for (uint64_t i = 0; i < frame.size; i++)
        assert(frame.cpu[i] == static_cast<uint8_t>((i * 131u + 7u) & 0xffu));

    // 3.13 MiB fits one 4 MiB staging BO, so the whole frame was a single call on each side.
    assert(transport.stagingBytes() >= frame.size);
    assert(transport.stagingBytes() <= PHXN_VCN_BULK_IO_MAX);

    const uint32_t staging = transport.stagingHandle();
    assert(staging != 0);
    transport.close();
    assert(std::find(kernel.freedHandles.begin(), kernel.freedHandles.end(), staging) !=
           kernel.freedHandles.end());
    for (const auto &entry : kernel.buffers)
        assert(!entry.second.live);
    freeKernel(kernel);
}

// A pre-selector-127 kernel answers BadArgument/Unsupported. The transport must fall back to the
// selector-126 loop, keep the connection usable, and never issue 127 again.
void testBulkFallsBackToArenaIo() {
    FakeKernel kernel;
    kernel.bulkUnsupported = true;
    PhxBringupVcnTransport transport(std::make_unique<FakeOps>(kernel));

    UserClientConfig config = makeConfig();
    config.flags = PHXN_VCN_F_COHERENT_MC;
    assert(transport.open(config));
    assert(transport.coherentMc());

    Transport::Buffer a = transport.allocate(4096, 4096);
    assert(a.handle != 0 && a.cpu);
    memset(a.cpu, 0x5C, static_cast<size_t>(a.size));
    transport.flushCpuWrites(a, 0, a.size);
    assert(kernel.bulkIos.empty());
    assert(kernel.arenaIoChunks.size() == 4);   // 4 x 1024 B through selector 126
    for (uint32_t bytes : kernel.arenaIoChunks)
        assert(bytes <= PHXN_VCN_ARENA_IO_MAX);
    for (size_t i = 0; i < static_cast<size_t>(a.size); i++)
        assert(kernel.arena[i] == 0x5C);
    assert(!transport.bulkIoEnabled());

    // A later transfer does not retry 127: exactly one probe in the whole connection.
    memset(a.cpu, 0x6D, static_cast<size_t>(a.size));
    transport.flushCpuWrites(a, 0, a.size);
    assert(kernel.arenaIoChunks.size() == 8);
    const auto bulkCalls = std::count(kernel.selectors.begin(), kernel.selectors.end(),
                                      PHXN_SEL_VCN_BULK_IO);
    assert(bulkCalls == 1);
    for (size_t i = 0; i < static_cast<size_t>(a.size); i++)
        assert(kernel.arena[i] == 0x6D);

    // Readback takes the same 126 fallback and still returns the arena's bytes.
    memset(kernel.arena.data(), 0x7E, static_cast<size_t>(a.size));
    assert(transport.readback(a, 0, a.size) == 0);
    for (size_t i = 0; i < static_cast<size_t>(a.size); i++)
        assert(a.cpu[i] == 0x7E);

    transport.close();
    freeKernel(kernel);
}

// The staging BO starts at 4 MiB for small bulk pushes and must grow cleanly to a whole 4K P010
// surface (~25.1 MiB), which still fits ONE selector-127 call (<= 32 MiB). The old 4 MiB BO is
// unmapped and freed before the larger one is created, so growth leaks nothing.
void testStagingGrowth4KP010Frame() {
    FakeKernel kernel;
    PhxBringupVcnTransport transport(std::make_unique<FakeOps>(kernel));

    UserClientConfig config = makeConfig();
    config.codecFourcc = PHXN_VCN_CODEC_AVC1;
    config.codedWidth = 1920;
    config.codedHeight = 1080;
    config.bitDepth = 8;
    config.dpbSlots = phx_vcn::coherentDpbSlotsForStream(PHXN_VCN_CODEC_AVC1, 1920, 1080, 8, 4);
    config.ringDwords = phx_vcn::kCoherentArenaRingDwords;
    config.flags = PHXN_VCN_F_COHERENT_MC;
    assert(config.dpbSlots != 0);
    assert(transport.open(config));
    assert(transport.coherentMc());

    // A small push creates the initial 4 MiB staging BO.
    Transport::Buffer small = transport.allocate(4096, 4096);
    assert(small.handle != 0 && small.cpu);
    memset(small.cpu, 0x21, static_cast<size_t>(small.size));
    transport.flushCpuWrites(small, 0, small.size);
    assert(kernel.bulkIos.size() == 1);
    assert(transport.stagingBytes() == (4u << 20));
    const uint32_t smallStaging = transport.stagingHandle();
    assert(smallStaging != 0);

    // One 4K P010 surface: pitch-aligned 3840x2160 10-bit = 25,067,520 B, under the 32 MiB cap.
    const uint64_t frameBytes = phx_vcn::coherentSurfaceBytes(3840, 2160, 10, 64);
    assert(frameBytes != 0 && frameBytes < PHXN_VCN_BULK_IO_MAX);
    Transport::Buffer frame = transport.allocate(frameBytes, 256);
    assert(frame.handle != 0 && frame.cpu);
    assert(frame.size >= frameBytes);
    for (uint64_t i = 0; i < frame.size; i++)
        frame.cpu[i] = static_cast<uint8_t>((i * 53u + 3u) & 0xffu);

    const size_t bulkBefore = kernel.bulkIos.size();
    transport.flushCpuWrites(frame, 0, frame.size);
    assert(kernel.bulkIos.size() == bulkBefore + 1);   // one 127 call, no 126 fallback
    assert(kernel.bulkIos.back().op == PHXN_VCN_BULK_BO_TO_ARENA);
    assert(kernel.bulkIos.back().bytes == frame.size);
    assert(transport.stagingBytes() >= frame.size);
    assert(transport.stagingBytes() <= PHXN_VCN_BULK_IO_MAX);
    assert(transport.stagingHandle() != smallStaging);
    // The old 4 MiB BO was freed before the larger one was allocated: no leak, one live BO.
    assert(std::find(kernel.freedHandles.begin(), kernel.freedHandles.end(), smallStaging) !=
           kernel.freedHandles.end());
    size_t liveBos = 0;
    for (const auto &entry : kernel.buffers)
        liveBos += entry.second.live ? 1u : 0u;
    assert(liveBos == 1);   // only the grown staging BO

    const uint64_t frameOffset = frame.va - transport.arenaVa();
    for (uint64_t i = 0; i < frame.size; i++)
        assert(kernel.arena[frameOffset + i] ==
               static_cast<uint8_t>((i * 53u + 3u) & 0xffu));

    // The same grown BO serves the readback in one call.
    for (uint64_t i = 0; i < frame.size; i++)
        kernel.arena[frameOffset + i] = static_cast<uint8_t>((i * 97u + 5u) & 0xffu);
    assert(transport.readback(frame, 0, frame.size) == 0);
    assert(kernel.bulkIos.size() == bulkBefore + 2);
    assert(kernel.bulkIos.back().op == PHXN_VCN_BULK_ARENA_TO_BO);
    for (uint64_t i = 0; i < frame.size; i++)
        assert(frame.cpu[i] == static_cast<uint8_t>((i * 97u + 5u) & 0xffu));

    const uint32_t grownStaging = transport.stagingHandle();
    transport.close();
    assert(std::find(kernel.freedHandles.begin(), kernel.freedHandles.end(), grownStaging) !=
           kernel.freedHandles.end());
    for (const auto &entry : kernel.buffers)
        assert(!entry.second.live);
    freeKernel(kernel);
}

// An unaligned `off`/`len` must never produce an unaligned selector-127 chunk or run past the
// staging BO. The head is rounded down to the 4-byte boundary (inside this same buffer, like the
// 126 loop) and the final chunk carries the non-multiple-of-4 tail; both directions stay bit-exact.
void testBulkUnalignedRange() {
    FakeKernel kernel;
    PhxBringupVcnTransport transport(std::make_unique<FakeOps>(kernel));

    UserClientConfig config = makeConfig();
    config.flags = PHXN_VCN_F_COHERENT_MC;
    assert(transport.open(config));
    assert(transport.coherentMc());

    Transport::Buffer buf = transport.allocate(8192, 4096);
    assert(buf.handle != 0 && buf.cpu);
    memset(buf.cpu, 0x33, static_cast<size_t>(buf.size));
    for (uint64_t i = 1023; i < 3023; i++)
        buf.cpu[i] = static_cast<uint8_t>((i * 29u + 7u) & 0xffu);

    const size_t bulkBefore = kernel.bulkIos.size();
    transport.flushCpuWrites(buf, 1023, 2000);   // > 1024 B: bulk, unaligned start and tail
    assert(kernel.bulkIos.size() == bulkBefore + 1);
    const FakeKernel::BulkIo &write = kernel.bulkIos.back();
    assert(write.op == PHXN_VCN_BULK_BO_TO_ARENA);
    assert((write.arenaOffset & 3ull) == 0);          // 4-byte-aligned arena offset
    assert(write.boOffset == 0);
    assert(write.bytes == 2003u);                     // head-rounded: [1020, 3023)
    const uint64_t bufOffset = buf.va - transport.arenaVa();
    assert(write.arenaOffset == bufOffset + 1020u);
    for (uint64_t i = 1020; i < 3023; i++)
        assert(kernel.arena[bufOffset + i] == buf.cpu[i]);

    // Readback of the same unaligned range copies the head-rounded span back into the shadow.
    for (uint64_t i = 1020; i < 3023; i++)
        kernel.arena[bufOffset + i] = static_cast<uint8_t>((i * 71u + 13u) & 0xffu);
    assert(transport.readback(buf, 1023, 2000) == 0);
    assert(kernel.bulkIos.size() == bulkBefore + 2);
    assert(kernel.bulkIos.back().op == PHXN_VCN_BULK_ARENA_TO_BO);
    assert(kernel.bulkIos.back().bytes == 2003u);
    for (uint64_t i = 1020; i < 3023; i++)
        assert(buf.cpu[i] == static_cast<uint8_t>((i * 71u + 13u) & 0xffu));

    transport.close();
    freeKernel(kernel);
}

// The pool-budget seam: a fake kernel reports whatever budget a test sets, and the base-class
// default (no IORegistry query) is 0, which the backend turns into PHXN_VCN_MAX_MC_ARENA.
void testPoolQuerySeam() {
    FakeKernel kernel;
    kernel.arenaPoolBytes = phx_vcn::kLegacyBar0CoherentPoolBytes;
    kernel.gpuVmPoolBytes = 3ull << 30;
    FakeOps ops(kernel);
    assert(phx_vcn::queryCoherentPoolBytesWith(ops) == phx_vcn::kLegacyBar0CoherentPoolBytes);
    assert(phx_vcn::queryGpuVmPoolBytesWith(ops) == (3ull << 30));
    kernel.arenaPoolBytes = 0;
    assert(phx_vcn::queryCoherentPoolBytesWith(ops) == 0);
    kernel.gpuVmPoolBytes = 0;
    assert(phx_vcn::queryGpuVmPoolBytesWith(ops) == 0);
}

// VCN-TAKEOVER-06: additive selector-returned pool budgets (QUERYINFO reserved[0..1] and
// VCN_STATS reserved). New kext: selector hit with zero ioreg property reads (WebKit.GPU sandbox
// simulation). Old kext: reserved words stay zero and the property fallback is used. Neither
// readable: 0 so callers use their bounded defaults instead of failing.
void testSelectorPoolBudgetsAndWebKitSandboxFallback() {
    const auto issued = [](const FakeKernel &k, uint32_t selector) {
        return std::find(k.selectors.begin(), k.selectors.end(), selector) != k.selectors.end();
    };
    // 1. New kext + WebKit.GPU sandbox (iokit-get-properties denied): selectors still answer,
    //    including through the standalone query functions and the dynamic GPUVM probe.
    {
        FakeKernel kernel;
        kernel.vcnPoolsAbi = true;
        kernel.selectorCoherentPoolBytes = phx_vcn::kLegacyBar0CoherentPoolBytes;
        kernel.gpuVmPoolBytes = 3ull << 30;
        kernel.propertyDenied = true;
        kernel.arenaPoolBytes = 11ull << 20;   // stale property must never be consulted
        kernel.gpuVmAvailable = true;
        FakeOps ops(kernel);
        assert(queryCoherentPoolBytesWith(ops) == phx_vcn::kLegacyBar0CoherentPoolBytes);
        assert(queryGpuVmPoolBytesWith(ops) == (3ull << 30));
        assert(issued(kernel, PHXN_SEL_VCN_STATS));
        assert(kernel.openedService.empty());
        uint64_t pool = 0;
        assert(probeUserClientGpuVmBoWith(ops, &pool));
        assert(pool == (3ull << 30));
        assert(kernel.openedService.empty());
        assert(kernel.contextHandle == 0 && kernel.liveContexts == 0);
    }
    // 2. New kext transport open caches both selector budgets and resets them on close().
    {
        FakeKernel kernel;
        kernel.vcnPoolsAbi = true;
        kernel.selectorCoherentPoolBytes = 96ull << 20;
        kernel.gpuVmPoolBytes = 2500ull << 20;
        kernel.propertyDenied = true;
        PhxBringupVcnTransport transport(std::make_unique<FakeOps>(kernel));
        assert(transport.open(makeConfig()));
        assert(transport.poolBudgetsFromSelector());
        assert(transport.coherentPoolBytes() == (96ull << 20));
        assert(transport.gpuVmPoolBytes() == (2500ull << 20));
        assert(issued(kernel, PHXN_SEL_VCN_STATS));
        transport.close();
        assert(!transport.poolBudgetsFromSelector());
        assert(transport.coherentPoolBytes() == 0 && transport.gpuVmPoolBytes() == 0);
        freeKernel(kernel);
    }
    // 3. Old kext (reserved[1] == 0): no VCN_STATS call, registry-property fallback supplies the
    //    budgets exactly as before the additive selector exposure.
    {
        FakeKernel kernel;
        kernel.vcnPoolsAbi = false;
        kernel.arenaPoolBytes = phx_vcn::kLegacyBar0CoherentPoolBytes;
        kernel.gpuVmPoolBytes = 1ull << 30;
        PhxBringupVcnTransport transport(std::make_unique<FakeOps>(kernel));
        assert(transport.open(makeConfig()));
        assert(!transport.poolBudgetsFromSelector());
        assert(transport.coherentPoolBytes() == phx_vcn::kLegacyBar0CoherentPoolBytes);
        assert(transport.gpuVmPoolBytes() == (1ull << 30));
        assert(!issued(kernel, PHXN_SEL_VCN_STATS));
        transport.close();
        assert(kernel.openedService.empty());
        freeKernel(kernel);
    }
    // 4. Old kext + WebKit.GPU sandbox (property denied): neither source is readable -> 0, so the
    //    planners keep their bounded defaults (128 MiB coherent / dynamic GPUVM quotas).
    {
        FakeKernel kernel;
        kernel.vcnPoolsAbi = false;
        kernel.arenaPoolBytes = phx_vcn::kLegacyBar0CoherentPoolBytes;
        kernel.gpuVmPoolBytes = 3ull << 30;
        kernel.propertyDenied = true;
        FakeOps ops(kernel);
        assert(queryCoherentPoolBytesWith(ops) == 0);
        assert(queryGpuVmPoolBytesWith(ops) == 0);
        PhxBringupVcnTransport transport(std::make_unique<FakeOps>(kernel));
        assert(transport.open(makeConfig()));
        assert(!transport.poolBudgetsFromSelector());
        assert(transport.coherentPoolBytes() == 0 && transport.gpuVmPoolBytes() == 0);
        transport.close();
        freeKernel(kernel);
    }
    // 5. New kext authority: the selector values win over a stale registry property.
    {
        FakeKernel kernel;
        kernel.vcnPoolsAbi = true;
        kernel.selectorCoherentPoolBytes = 64ull << 20;
        kernel.arenaPoolBytes = 128ull << 20;      // stale property
        kernel.gpuVmPoolBytes = 2ull << 30;        // selector value
        kernel.propertyGpuVmPoolBytes = 512ull << 20;   // stale property
        FakeOps ops(kernel);
        assert(queryCoherentPoolBytesWith(ops) == (64ull << 20));
        assert(queryGpuVmPoolBytesWith(ops) == (2ull << 30));
        PhxBringupVcnTransport transport(std::make_unique<FakeOps>(kernel));
        assert(transport.open(makeConfig()));
        assert(transport.poolBudgetsFromSelector());
        assert(transport.coherentPoolBytes() == (64ull << 20));
        assert(transport.gpuVmPoolBytes() == (2ull << 30));
        transport.close();
        freeKernel(kernel);
    }
}

// A kernel that predates the additive flag refuses the coherent create; the transport must fall
// back to the GPUVM BO path and stay fully usable.
void testCoherentFallsBackToGpuVm() {
    FakeKernel kernel;
    kernel.arenaCreateFails = true;
    PhxBringupVcnTransport transport(std::make_unique<FakeOps>(kernel));

    UserClientConfig config = makeConfig();
    config.flags = PHXN_VCN_F_COHERENT_MC;
    assert(transport.open(config));
    assert(!transport.coherentMc());
    assert(transport.vmid() == PHXN_VMID);
    assert(transport.config().flags == PHXN_VCN_F_GPUVM);

    Transport::Buffer a = transport.allocate(4096, 4096);
    assert(a.handle != 0 && a.cpu);
    assert(!kernel.buffers.empty());   // the GPUVM BO path allocated and mapped

    transport.close();
    freeKernel(kernel);
}

// A kernel that DOES know PHXN_VCN_F_COHERENT_MC and refuses the create because the resource is
// unavailable (the 58 MiB pool is exhausted, or an IOReturn-level NoResources) must make open()
// fail closed. It must never retry with PHXN_VCN_F_GPUVM: that path submits an IB the VCN fetches
// untranslated, which is what stalled and masked Stage 6H's resource refusal.
void testCoherentResourceFailureFailsClosed() {
    for (int mode = 0; mode < 2; mode++) {
        FakeKernel kernel;
        if (mode == 0)
            kernel.arenaCreateNoResources = true;   // ctx_out.status = NoResources
        else
            kernel.arenaCreateIoNoResources = true; // kIOReturnNoResources
        PhxBringupVcnTransport transport(std::make_unique<FakeOps>(kernel));

        UserClientConfig config = makeConfig();
        config.codedWidth = 1920;
        config.codedHeight = 1080;
        config.flags = PHXN_VCN_F_COHERENT_MC;
        assert(!transport.open(config));
        assert(!transport.isOpen());

        // Exactly one create attempt, coherent only. No GPUVM retry, no BO/GPUVM machinery.
        assert(kernel.ctxCreateFlags.size() == 1);
        assert(kernel.ctxCreateFlags[0] == PHXN_VCN_F_COHERENT_MC);
        assert(kernel.contextHandle == 0 && kernel.liveContexts == 0);
        assert(kernel.buffers.empty());
        const auto has = [&](uint32_t selector) {
            return std::find(kernel.selectors.begin(), kernel.selectors.end(), selector) !=
                   kernel.selectors.end();
        };
        assert(!has(PHXN_SEL_BOCREATE));
        assert(!has(PHXN_SEL_GEMVA));
        assert(kernel.openedService.empty());
        freeKernel(kernel);
    }
}

// The kernel's own charge over the legacy 58 MiB pool is refused before any context exists, and the
// transport still does not fall back. This is the "oversized stream" gate at the transport level.
void testCoherentOversizedRequestFailsClosed() {
    FakeKernel kernel;
    kernel.arenaPoolBytes = phx_vcn::kLegacyBar0CoherentPoolBytes;
    PhxBringupVcnTransport transport(std::make_unique<FakeOps>(kernel));

    UserClientConfig config = makeConfig();
    config.codecFourcc = PHXN_VCN_CODEC_AVC1;
    config.codedWidth = 3840;   // 3840x2160 NV12 with 16 DPB slots charges ~202 MiB
    config.codedHeight = 2160;
    config.bitDepth = 8;
    config.dpbSlots = 16;
    config.flags = PHXN_VCN_F_COHERENT_MC;
    assert(!transport.open(config));
    assert(kernel.ctxCreateFlags.size() == 1);
    assert(kernel.ctxCreateFlags[0] == PHXN_VCN_F_COHERENT_MC);
    assert(kernel.contextHandle == 0 && kernel.liveContexts == 0);
    freeKernel(kernel);
}

// The Stage 10A 128 MiB coherent pool must hold every stream the plug-in is required to decode,
// including 4K H.264 / HEVC Main with four references and 4K HEVC Main10 P010 with two. The planner
// picks dpb_slots, the fake kernel allocates exactly that charge, and the client then performs the
// decoder's real high-water allocations (session+hw context, messages, bitstream, refs+1 DPB
// surfaces, one target, the IB through submit()) and retires a fence. No allocation is allowed to
// run past arena_bytes.
struct CoherentStreamCase {
    const char *name;
    uint32_t codec;
    uint32_t width;
    uint32_t height;
    uint32_t bitDepth;
    uint32_t refs;
};

void testCoherentPoolFitsRequiredStreams() {
    const CoherentStreamCase cases[] = {
        {"320x240 H.264", PHXN_VCN_CODEC_AVC1, 320, 240, 8, 2},
        {"1080p H.264 NV12", PHXN_VCN_CODEC_AVC1, 1920, 1080, 8, 4},
        {"1080p HEVC NV12", PHXN_VCN_CODEC_HVC1, 1920, 1080, 8, 4},
        {"1080p HEVC Main10 P010", PHXN_VCN_CODEC_HVC1, 1920, 1080, 10, 2},
        {"4K H.264 NV12", PHXN_VCN_CODEC_AVC1, 3840, 2160, 8, 4},
        {"4K HEVC Main NV12", PHXN_VCN_CODEC_HVC1, 3840, 2160, 8, 4},
        {"4K HEVC Main10 P010", PHXN_VCN_CODEC_HVC1, 3840, 2160, 10, 2},
        {"1080p VP9 Profile 0", PHXN_VCN_CODEC_VP9, 1920, 1080, 8, 8},
        {"1080p VP9 Profile 2 10-bit", PHXN_VCN_CODEC_VP9, 1920, 1080, 10, 8},
        {"1080p AV1 Main 8-bit", PHXN_VCN_CODEC_AV1, 1920, 1080, 8, 8},
        {"1080p AV1 Main 10-bit", PHXN_VCN_CODEC_AV1, 1920, 1080, 10, 8},
    };
    for (const CoherentStreamCase &c : cases) {
        const uint32_t slots = phx_vcn::coherentDpbSlotsForStream(c.codec, c.width, c.height,
                                                                  c.bitDepth, c.refs);
        assert(slots >= c.refs + 1);
        assert(slots <= PHXN_VCN_MAX_DPB);
        const uint64_t charge =
            phx_vcn::coherentKernelArenaBytes(c.width, c.height, c.bitDepth, slots);
        assert(charge != 0 && charge <= phx_vcn::kMaxCoherentPoolBytes);

        FakeKernel kernel;
        kernel.arenaPoolBytes = phx_vcn::kMaxCoherentPoolBytes;
        PhxBringupVcnTransport transport(std::make_unique<FakeOps>(kernel));

        UserClientConfig config{};
        config.codecFourcc = c.codec;
        config.codedWidth = c.width;
        config.codedHeight = c.height;
        config.bitDepth = c.bitDepth;
        config.dpbSlots = slots;
        config.ringDwords = phx_vcn::kCoherentArenaRingDwords;
        config.waitTimeoutMs = 2000;
        config.flags = PHXN_VCN_F_COHERENT_MC;
        assert(transport.open(config));
        assert(transport.coherentMc());
        assert(transport.vmid() == 0);
        assert(transport.arenaBytes() == charge);

        const uint32_t align = phx_vcn::coherentDpbAlignment(c.codec, c.bitDepth);
        const uint64_t surface = phx_vcn::coherentSurfaceBytes(c.width, c.height, c.bitDepth, align);
        const uint64_t hwCtx =
            phx_vcn::coherentHwContextBytes(c.codec, c.width, c.height, c.bitDepth, c.refs);
        assert(surface != 0 && hwCtx != 0);

        uint64_t allocated = 0;
        const auto alloc = [&](uint64_t bytes, uint32_t alignment) {
            Transport::Buffer b = transport.allocate(bytes, alignment);
            assert(b.handle != 0 && b.cpu);
            assert(b.va >= transport.arenaVa());
            assert(b.va + b.size <= transport.arenaVa() + transport.arenaBytes());
            allocated += b.size;
            return b;
        };

        Transport::Buffer session =
            alloc(phx_vcn::kCoherentSessionContextBytes + hwCtx, 4096);
        Transport::Buffer embedded = alloc(phx_vcn::kCoherentEmbeddedBytes, 256);
        Transport::Buffer bitstream = alloc(phx_vcn::kCoherentBitstreamFloorBytes, 256);
        std::vector<Transport::Buffer> dpb;
        for (uint32_t i = 0; i < c.refs + 1u; i++)
            dpb.push_back(alloc(surface, 256));
        Transport::Buffer target = alloc(surface, 256);
        (void)session;
        (void)embedded;
        (void)bitstream;
        (void)target;

        // submit() allocates its 4 KiB IB from the same arena; the planner budgeted it.
        const uint32_t ib[4] = {0x11111111u, 0x22222222u, 0x33333333u, 0x44444444u};
        uint32_t seq = 0;
        assert(transport.submit(ib, 4, seq) == 0);
        assert(transport.isComplete(seq) == 1);
        assert(allocated + phx_vcn::kCoherentIbBytes <= transport.arenaBytes());

        transport.close();
        assert(kernel.contextHandle == 0 && kernel.liveContexts == 0);
        freeKernel(kernel);

        (void)c.name;
    }
}

// The 128 MiB high-UMA pool unlocks 1080p AV1 Main 8/10-bit and VP9 Profile 2 10-bit with the
// full eight-reference map; the legacy 58 MiB BAR0 pool refuses all three. A bypassed client that
// asks the 58 MiB kernel anyway still gets a fail-closed refusal, and a 128 MiB pool whose backing
// allocation failed (OOM) fails closed without ever retrying GPUVM.
void testVp9Av1_1080p128MiBAcceptanceAndOom() {
    struct Budget {
        const char *name;
        uint32_t codec;
        uint32_t bitDepth;
        uint32_t slots128;
        bool refused58;
    };
    const Budget cases[] = {
        {"VP9 1080p 8-bit", PHXN_VCN_CODEC_VP9, 8, 14, false},
        {"VP9 1080p 10-bit", PHXN_VCN_CODEC_VP9, 10, 11, true},
        {"AV1 1080p 8-bit", PHXN_VCN_CODEC_AV1, 8, 22, true},
        {"AV1 1080p 10-bit", PHXN_VCN_CODEC_AV1, 10, 15, true},
    };
    for (const Budget &b : cases) {
        const uint32_t slots128 = phx_vcn::coherentDpbSlotsForStream(
            b.codec, 1920, 1080, b.bitDepth, 8, phx_vcn::kMaxCoherentPoolBytes);
        const uint32_t slots58 = phx_vcn::coherentDpbSlotsForStream(
            b.codec, 1920, 1080, b.bitDepth, 8, phx_vcn::kLegacyBar0CoherentPoolBytes);
        assert(slots128 == b.slots128 && slots128 >= 9u && slots128 <= PHXN_VCN_MAX_DPB);
        if (b.refused58)
            assert(slots58 == 0);
        else
            assert(slots58 == b.slots128);
        const uint64_t need = phx_vcn::coherentClientArenaBytes(b.codec, 1920, 1080, b.bitDepth, 8);
        const uint64_t charge = phx_vcn::coherentKernelArenaBytes(1920, 1080, b.bitDepth, slots128);
        assert(need != 0 && need <= charge && charge <= phx_vcn::kMaxCoherentPoolBytes);

        // 128 MiB pool accepts the stream.
        {
            FakeKernel kernel;
            kernel.arenaPoolBytes = phx_vcn::kMaxCoherentPoolBytes;
            PhxBringupVcnTransport transport(std::make_unique<FakeOps>(kernel));
            UserClientConfig config{};
            config.codecFourcc = b.codec;
            config.codedWidth = 1920;
            config.codedHeight = 1080;
            config.bitDepth = b.bitDepth;
            config.dpbSlots = slots128;
            config.ringDwords = phx_vcn::kCoherentArenaRingDwords;
            config.waitTimeoutMs = 2000;
            config.flags = PHXN_VCN_F_COHERENT_MC;
            assert(transport.open(config));
            assert(transport.coherentMc() && transport.vmid() == 0);
            assert(transport.arenaBytes() == charge);
            transport.close();
            freeKernel(kernel);
        }
        // A kernel pinned to the 58 MiB fallback refuses the refused streams before any context exists.
        if (b.refused58) {
            FakeKernel kernel;
            kernel.arenaPoolBytes = phx_vcn::kLegacyBar0CoherentPoolBytes;
            PhxBringupVcnTransport transport(std::make_unique<FakeOps>(kernel));
            UserClientConfig config{};
            config.codecFourcc = b.codec;
            config.codedWidth = 1920;
            config.codedHeight = 1080;
            config.bitDepth = b.bitDepth;
            config.dpbSlots = slots128;   // planner would never pick this on 58 MiB; kernel refuses it
            config.ringDwords = phx_vcn::kCoherentArenaRingDwords;
            config.waitTimeoutMs = 2000;
            config.flags = PHXN_VCN_F_COHERENT_MC;
            assert(!transport.open(config));
            assert(!transport.isOpen());
            assert(kernel.ctxCreateFlags.size() == 1);
            assert(kernel.ctxCreateFlags[0] == PHXN_VCN_F_COHERENT_MC);
            assert(kernel.contextHandle == 0 && kernel.liveContexts == 0);
            assert(kernel.buffers.empty());
            assert(kernel.openedService.empty());
            freeKernel(kernel);
        }
    }

    // OOM on the full 128 MiB pool: kernel answers NoResources, transport fails closed, no GPUVM retry.
    FakeKernel oom;
    oom.arenaPoolBytes = phx_vcn::kMaxCoherentPoolBytes;
    oom.arenaCreateNoResources = true;
    PhxBringupVcnTransport transport(std::make_unique<FakeOps>(oom));
    UserClientConfig config{};
    config.codecFourcc = PHXN_VCN_CODEC_AV1;
    config.codedWidth = 1920;
    config.codedHeight = 1080;
    config.bitDepth = 10;
    config.dpbSlots = 15;
    config.ringDwords = phx_vcn::kCoherentArenaRingDwords;
    config.waitTimeoutMs = 2000;
    config.flags = PHXN_VCN_F_COHERENT_MC;
    assert(!transport.open(config));
    assert(!transport.isOpen());
    assert(oom.ctxCreateFlags.size() == 1);
    assert(oom.ctxCreateFlags[0] == PHXN_VCN_F_COHERENT_MC);
    assert(oom.contextHandle == 0 && oom.liveContexts == 0);
    assert(oom.buffers.empty());
    const auto has = [&](uint32_t selector) {
        return std::find(oom.selectors.begin(), oom.selectors.end(), selector) != oom.selectors.end();
    };
    assert(!has(PHXN_SEL_BOCREATE));
    assert(!has(PHXN_SEL_GEMVA));
    freeKernel(oom);
}

// Above 128 MiB the planner refuses instead of producing a CREATE that can only fail. 4K HEVC
// Main10 with three references needs ~121 MiB of client buffers but the kernel charges whole
// frame-sized slots and the next count already exceeds the pool; 8K and 4K with sixteen references
// are past the pool outright. 0 means "fail closed cleanly". The legacy 58 MiB budget still
// refuses 4K with four references and 1080p Main10 with eight.
void testCoherentPlannerRefusesOversized() {
    assert(phx_vcn::coherentDpbSlotsForStream(PHXN_VCN_CODEC_HVC1, 3840, 2160, 10, 3) == 0);
    assert(phx_vcn::coherentDpbSlotsForStream(PHXN_VCN_CODEC_AVC1, 7680, 4320, 8, 1) == 0);
    assert(phx_vcn::coherentDpbSlotsForStream(PHXN_VCN_CODEC_AVC1, 3840, 2160, 8, 16) == 0);

    const uint64_t legacy = phx_vcn::kLegacyBar0CoherentPoolBytes;
    assert(phx_vcn::coherentDpbSlotsForStream(PHXN_VCN_CODEC_AVC1, 3840, 2160, 8, 4, legacy) == 0);
    assert(phx_vcn::coherentDpbSlotsForStream(PHXN_VCN_CODEC_HVC1, 1920, 1080, 10, 8, legacy) == 0);
    assert(phx_vcn::coherentDpbSlotsForStream(PHXN_VCN_CODEC_AVC1, 1920, 1080, 8, 16, legacy) == 0);

    // The same streams at a reference count that fits the 128 MiB pool are accepted.
    assert(phx_vcn::coherentDpbSlotsForStream(PHXN_VCN_CODEC_AVC1, 3840, 2160, 8, 4) != 0);
    assert(phx_vcn::coherentDpbSlotsForStream(PHXN_VCN_CODEC_HVC1, 1920, 1080, 10, 2) != 0);
}

void testTimeoutQuarantinesBuffers() {    FakeKernel kernel;
    kernel.waitFaults = true;
    PhxBringupVcnTransport transport(std::make_unique<FakeOps>(kernel));
    assert(transport.open(makeConfig()));

    Transport::Buffer a = transport.allocate(4096, 4096);
    assert(a.handle != 0);
    uint32_t seq = 0;
    assert(transport.submit(reinterpret_cast<const uint32_t *>(a.cpu), 1, seq) == 0);
    assert(transport.isComplete(seq) == -EIO);
    assert(transport.fault() == -EIO);
    // Subsequent submits refuse immediately without touching the kernel.
    const size_t submitsBefore = kernel.selectors.size();
    uint32_t seq2 = 0;
    assert(transport.submit(reinterpret_cast<const uint32_t *>(a.cpu), 1, seq2) == -EIO);
    assert(kernel.selectors.size() == submitsBefore);

    // release() must not free a buffer the GPU may still DMA.
    const size_t freedBefore = kernel.freedHandles.size();
    transport.release(a);
    assert(kernel.freedHandles.size() == freedBefore);

    // close() reclaims it (and the internal IB buffer) idempotently.
    transport.close();
    assert(kernel.freedHandles.size() >= freedBefore + 1);
    assert(kernel.contextHandle == 0);
    freeKernel(kernel);
}

void testInvalidRequests() {
    FakeKernel kernel;
    PhxBringupVcnTransport transport(std::make_unique<FakeOps>(kernel));
    assert(transport.open(makeConfig()));

    const size_t selectorsBefore = kernel.selectors.size();
    assert(transport.allocate(0, 4096).handle == 0);
    assert(transport.allocate(PHXN_VCN_MAX_ARENA + 1, 4096).handle == 0);
    assert(transport.allocate(4096, 3000).handle == 0);
    assert(kernel.selectors.size() == selectorsBefore);

    uint32_t seq = 0;
    assert(transport.submit(nullptr, 4, seq) == -EINVAL);
    assert(transport.submit(reinterpret_cast<const uint32_t *>(&seq), 0, seq) == -EINVAL);
    assert(transport.submit(reinterpret_cast<const uint32_t *>(&seq), PHXN_VCN_MAX_IB_DW + 1, seq) ==
           -EINVAL);
    // dwords + the 4-dword signature must fit PHXN_VCN_MAX_IB_DW.
    assert(transport.submit(reinterpret_cast<const uint32_t *>(&seq), PHXN_VCN_MAX_IB_DW - 3, seq) ==
           -EINVAL);
    assert(transport.isComplete(0) == -EINVAL);

    transport.close();
    freeKernel(kernel);
}

void testConfigValidation() {
    FakeKernel kernel;
    PhxBringupVcnTransport transport(std::make_unique<FakeOps>(kernel));

    UserClientConfig bad = makeConfig();
    bad.codecFourcc = 0;
    assert(!transport.open(bad));
    bad = makeConfig();
    bad.bitDepth = 10;  // HVC1 accepts 10-bit
    assert(transport.open(bad));
    transport.close();
    bad.codecFourcc = PHXN_VCN_CODEC_AVC1;  // 10-bit H.264 is not supported
    assert(!transport.open(bad));
    bad = makeConfig();
    bad.codedWidth = 0;
    assert(!transport.open(bad));
    bad = makeConfig();
    bad.waitTimeoutMs = 5000;
    assert(!transport.open(bad));
    bad = makeConfig();
    bad.flags = 0;
    assert(!transport.open(bad));
    bad = makeConfig();
    bad.flags = PHXN_VCN_F_COHERENT_MC | PHXN_VCN_F_GPUVM_BO;
    assert(!transport.open(bad));
    bad = makeConfig();
    bad.flags = PHXN_VCN_F_GPUVM | PHXN_VCN_F_GPUVM_BO;
    assert(!transport.open(bad));
    freeKernel(kernel);
}

// The probe VT runs at decoder-factory time must negotiate HELLO + QUERYINFO only: no VCN context,
// no BOs, no mapped memory.
void testProbeIsLightweight() {
    FakeKernel kernel;
    FakeOps ops(kernel);
    assert(probeUserClientAbiWith(ops));
    assert(!kernel.selectors.empty());
    for (uint32_t selector : kernel.selectors)
        assert(selector == PHXN_SEL_HELLO || selector == PHXN_SEL_QUERYINFO);
    assert(kernel.buffers.empty());
    assert(kernel.openedService.empty());
    freeKernel(kernel);

    FakeKernel gateOff;
    gateOff.advertiseVcn = false;
    FakeOps gateOffOps(gateOff);
    assert(!probeUserClientAbiWith(gateOffOps));
    for (uint32_t selector : gateOff.selectors)
        assert(selector == PHXN_SEL_HELLO);
    assert(gateOff.buffers.empty());
    assert(gateOff.openedService.empty());
    freeKernel(gateOff);
}

// The transport's IB must be byte-for-byte the one the production unified-ring encoder produces
// with prependSignature = true.
struct RecordingRingDevice final : public RingDevice {
    struct Mapping {
        Transport::Buffer buffer;
        uint8_t *cpu = nullptr;
    };
    std::vector<Mapping> mappings;

    ~RecordingRingDevice() override {
        for (Mapping &m : mappings)
            free(m.cpu);
    }

    Transport::Buffer allocate(uint64_t size, uint32_t alignment) override {
        Transport::Buffer b{};
        if (alignment == 0)
            alignment = 16;
        nextVa_ = (nextVa_ + alignment - 1u) & ~static_cast<uint64_t>(alignment - 1u);
        b.va = nextVa_;
        b.size = size;
        b.handle = nextHandle_++;
        b.cpu = static_cast<uint8_t *>(calloc(1, static_cast<size_t>(size)));
        assert(b.cpu);
        nextVa_ += size;
        mappings.push_back(Mapping{b, b.cpu});
        return b;
    }
    void release(const Transport::Buffer &b) override { (void)b; }
    void flushCpuWrites(const Transport::Buffer &, uint64_t, uint64_t) override {}
    int writeWptr(uint64_t) override { return 0; }
    int readFence32(const Transport::Buffer &, uint64_t, uint32_t &valueOut) override {
        valueOut = 1;  // the first (and only) submitted sequence
        return 0;
    }
    uint64_t nowMs() override { return 0; }
    void sleepMs(uint32_t) override {}

private:
    uint64_t nextVa_ = 0x100000000ull;
    uint32_t nextHandle_ = 1;
};

void testIbSignatureMatchesUnifiedRing() {
    FakeKernel kernel;
    PhxBringupVcnTransport transport(std::make_unique<FakeOps>(kernel));
    assert(transport.open(makeConfig()));

    const uint32_t ib[6] = {0x00000010u, 0x30000001u, 0xdeadbeefu, 0x00000008u,
                            0xffffffffu, 0x00000004u};
    uint32_t seq = 0;
    assert(transport.submit(ib, 6, seq) == 0);
    assert(kernel.lastIb.size() == 10);

    RecordingRingDevice device;
    UnifiedRingTransport ring(device);
    UnifiedRingTransport::Config cfg{};
    cfg.ringDw = 1024;
    cfg.vmid = 10;
    cfg.maxInFlight = 16;
    cfg.prependSignature = true;
    assert(ring.open(cfg) == 0);
    uint32_t ringSeq = 0;
    assert(ring.submit(ib, 6, ringSeq) == 0);

    const uint32_t *ringIb = nullptr;
    for (const RecordingRingDevice::Mapping &m : device.mappings) {
        if (m.buffer.size >= kernel.lastIb.size() * 4ull) {
            const auto *words = reinterpret_cast<const uint32_t *>(m.cpu);
            if (words[0] == 0x00000010u && words[1] == 0x30000002u) {
                ringIb = words;
                break;
            }
        }
    }
    assert(ringIb != nullptr);
    for (size_t i = 0; i < kernel.lastIb.size(); i++)
        assert(ringIb[i] == kernel.lastIb[i]);

    assert(ring.close() == 0);
    transport.close();
    freeKernel(kernel);
}

// Stage 2 dynamic per-BO VCN GPUVM: a kernel that grants PHXN_HELLO_F_VCN_GPUVMB and
// PHXN_INFO_VCN_GPUVMB gets a dynamic context, selector-130 BO allocate/free and selector-131
// upload/readback through the shared staging Sys BO; the IB BO is created with EXEC.
void testDynamicGpuVmLifecycle() {
    FakeKernel kernel;
    kernel.gpuVmAvailable = true;
    kernel.autoComplete = false;
    PhxBringupVcnTransport transport(std::make_unique<FakeOps>(kernel));

    UserClientConfig config = makeConfig();
    config.flags = PHXN_VCN_F_GPUVM_BO;
    assert(transport.open(config));
    assert(transport.dynamicGpuVm() && transport.gpuVmBo());
    assert(!transport.coherentMc());
    assert(transport.vmid() == 0);
    assert(transport.arenaVa() == 0 && transport.arenaBytes() == 0);
    assert(transport.config().flags == PHXN_VCN_F_GPUVM_BO);
    assert(kernel.ctxCreateFlags.size() == 1);
    assert(kernel.ctxCreateFlags[0] == PHXN_VCN_F_GPUVM_BO);
    // HELLO requested the dynamic capability on the additive second call.
    size_t helloCalls = 0;
    for (uint32_t selector : kernel.selectors)
        if (selector == PHXN_SEL_HELLO) helloCalls++;
    assert(helloCalls >= 2);

    Transport::Buffer a = transport.allocate(4096, 256);   // sub-page alignment floors to 4 KiB
    Transport::Buffer b = transport.allocate(8192, 4096);
    assert(a.handle != 0 && b.handle != 0 && a.handle != b.handle);
    assert(a.va != b.va);
    assert((a.va & 4095ull) == 0 && (b.va & 4095ull) == 0);
    assert(a.va >= 0x0000008010000000ull && a.va < 0x00000080fc000000ull);
    assert(b.va >= 0x0000008010000000ull && b.va < 0x00000080fc000000ull);
    assert(a.va + a.size <= b.va || b.va + b.size <= a.va);
    assert(a.cpu && b.cpu && a.size == 4096u && b.size == 8192u);
    assert(kernel.createdVcnBos.size() == 2);
    assert(kernel.vcnBos.at(a.handle).flags == (PHXN_VCN_BO_F_READ | PHXN_VCN_BO_F_WRITE));
    assert(kernel.vcnBos.at(b.handle).flags == (PHXN_VCN_BO_F_READ | PHXN_VCN_BO_F_WRITE));

    // Upload: selector 131 STAGING_TO_BO through the 4 MiB staging Sys BO (BOCREATE once).
    for (uint32_t i = 0; i < a.size; i++)
        a.cpu[i] = static_cast<uint8_t>((i * 19u + 5u) & 0xffu);
    transport.flushCpuWrites(a, 0, a.size);
    assert(kernel.vcnBoIos.size() == 1);
    assert(kernel.vcnBoIos[0].op == PHXN_VCN_BO_IO_STAGING_TO_BO);
    assert(kernel.vcnBoIos[0].boHandle == a.handle);
    assert(kernel.vcnBoIos[0].bytes == a.size);
    assert(kernel.vcnBoIos[0].boOffset == 0 && kernel.vcnBoIos[0].stagingOffset == 0);
    assert(transport.stagingHandle() != 0 && transport.stagingBytes() >= a.size);
    assert(transport.bulkIoEnabled());
    for (uint32_t i = 0; i < a.size; i++)
        assert(kernel.vcnBos.at(a.handle).data[i] == a.cpu[i]);

    // Readback: the GPU (or test) writes the BO, selector 131 BO_TO_STAGING refreshes the shadow.
    for (uint32_t i = 0; i < a.size; i++)
        kernel.vcnBos.at(a.handle).data[i] = static_cast<uint8_t>((i * 71u + 3u) & 0xffu);
    assert(transport.readback(a, 0, a.size) == 0);
    assert(kernel.vcnBoIos.size() == 2);
    assert(kernel.vcnBoIos[1].op == PHXN_VCN_BO_IO_BO_TO_STAGING);
    for (uint32_t i = 0; i < a.size; i++)
        assert(a.cpu[i] == static_cast<uint8_t>((i * 71u + 3u) & 0xffu));

    // Unaligned upload/readback head-rounds to the 4-byte boundary inside the same BO.
    memset(b.cpu, 0x22, static_cast<size_t>(b.size));
    for (uint32_t i = 1023; i < 3023; i++)
        b.cpu[i] = static_cast<uint8_t>((i * 29u + 7u) & 0xffu);
    transport.flushCpuWrites(b, 1023, 2000);
    assert(kernel.vcnBoIos.size() == 3);
    assert(kernel.vcnBoIos[2].op == PHXN_VCN_BO_IO_STAGING_TO_BO);
    assert(kernel.vcnBoIos[2].boOffset == 1020u);
    assert(kernel.vcnBoIos[2].bytes == 2003u);   // [1020, 3023)
    for (uint32_t i = 1020; i < 3023; i++)
        assert(kernel.vcnBos.at(b.handle).data[i] == b.cpu[i]);
    for (uint32_t i = 1020; i < 3023; i++)
        kernel.vcnBos.at(b.handle).data[i] = static_cast<uint8_t>((i * 37u + 11u) & 0xffu);
    assert(transport.readback(b, 1023, 2000) == 0);
    assert(kernel.vcnBoIos.size() == 4);
    assert(kernel.vcnBoIos[3].op == PHXN_VCN_BO_IO_BO_TO_STAGING);
    assert(kernel.vcnBoIos[3].boOffset == 1020u && kernel.vcnBoIos[3].bytes == 2003u);
    for (uint32_t i = 1020; i < 3023; i++)
        assert(b.cpu[i] == static_cast<uint8_t>((i * 37u + 11u) & 0xffu));

    // Submit: the transport creates its 4 KiB IB BO with EXEC, uploads the signature package via
    // selector 131 and submits ib_va = that BO's VA; the fake dynamic kernel fetches it there.
    const uint32_t ib[4] = {0x11111111u, 0x22222222u, 0x33333333u, 0x44444444u};
    uint32_t seq = 0;
    assert(transport.submit(ib, 4, seq) == 0);
    assert(seq != 0);
    assert(kernel.lastIb.size() == 8);
    assert(kernel.lastIb[0] == 0x00000010u && kernel.lastIb[1] == 0x30000002u);
    assert(kernel.lastIb[4] == ib[0] && kernel.lastIb[7] == ib[3]);
    // The last created VCN BO is the IB and must carry EXEC.
    const uint32_t ibHandle = kernel.createdVcnBos.back();
    assert(kernel.createdVcnBos.size() == 3);
    assert(kernel.vcnBos.at(ibHandle).flags & PHXN_VCN_BO_F_EXEC);
    assert(kernel.vcnBos.at(ibHandle).va != a.va && kernel.vcnBos.at(ibHandle).va != b.va);
    assert(transport.isComplete(seq) == 0);
    kernel.completeAll();
    assert(transport.isComplete(seq) == 1);

    transport.release(a);
    transport.release(b);
    assert(std::find(kernel.freedVcnBos.begin(), kernel.freedVcnBos.end(), a.handle) !=
           kernel.freedVcnBos.end());
    assert(std::find(kernel.freedVcnBos.begin(), kernel.freedVcnBos.end(), b.handle) !=
           kernel.freedVcnBos.end());

    const uint32_t staging = transport.stagingHandle();
    transport.close();
    assert(kernel.contextHandle == 0 && kernel.liveContexts == 0);
    assert(kernel.openedService.empty());
    // The IB, staging Sys BO and context are released; no live VCN BO or Sys BO remains.
    assert(std::find(kernel.freedVcnBos.begin(), kernel.freedVcnBos.end(), ibHandle) !=
           kernel.freedVcnBos.end());
    assert(std::find(kernel.freedHandles.begin(), kernel.freedHandles.end(), staging) !=
           kernel.freedHandles.end());
    for (const auto &entry : kernel.buffers)
        assert(!entry.second.live);
    for (const auto &entry : kernel.vcnBos)
        assert(!entry.second.live);
    freeKernel(kernel);
}

// Stage 2 4K HEVC Main10 P010: one 25,067,520 B BO flows through ONE selector-131 upload and ONE
// readback after staging grows from 4 MiB to the surface size (<= 32 MiB), bit-exact.
void testDynamic4KMain10SurfaceBO() {
    FakeKernel kernel;
    kernel.gpuVmAvailable = true;
    PhxBringupVcnTransport transport(std::make_unique<FakeOps>(kernel));

    UserClientConfig config = makeConfig();
    config.codecFourcc = PHXN_VCN_CODEC_HVC1;
    config.codedWidth = 3840;
    config.codedHeight = 2160;
    config.bitDepth = 10;
    config.dpbSlots = 8;
    config.flags = PHXN_VCN_F_GPUVM_BO;
    assert(phx_vcn::gpuVmDpbSlotsForStream(config.codecFourcc, config.codedWidth,
                                           config.codedHeight, config.bitDepth, 8) == 8);
    assert(transport.open(config));
    assert(transport.dynamicGpuVm());

    const uint64_t frameBytes = phx_vcn::gpuVmSurfaceBytes(3840, 2160, 10, 64);
    assert(frameBytes == 25067520ull);
    Transport::Buffer frame = transport.allocate(frameBytes, 256);
    assert(frame.handle != 0 && frame.cpu && frame.size == frameBytes);
    assert(frame.va >= 0x0000008010000000ull && frame.va + frame.size <= 0x00000080fc000000ull);
    for (uint64_t i = 0; i < frame.size; i++) {
        const uint8_t v = static_cast<uint8_t>((i * 53u + 3u) & 0xffu);
        frame.cpu[i] = v;
    }
    transport.flushCpuWrites(frame, 0, frame.size);
    assert(kernel.vcnBoIos.size() == 1);
    assert(kernel.vcnBoIos[0].op == PHXN_VCN_BO_IO_STAGING_TO_BO);
    assert(kernel.vcnBoIos[0].bytes == frameBytes);
    assert(kernel.vcnBoIos[0].boOffset == 0);
    assert(transport.stagingBytes() >= frameBytes && transport.stagingBytes() <= PHXN_VCN_BO_IO_MAX);
    const auto &boData = kernel.vcnBos.at(frame.handle).data;
    assert(boData.size() == frameBytes);
    for (uint64_t i = 0; i < frameBytes; i += 4099)
        assert(boData[i] == frame.cpu[i]);
    assert(boData[frameBytes - 1] == frame.cpu[frameBytes - 1]);

    for (uint64_t i = 0; i < frameBytes; i++)
        kernel.vcnBos.at(frame.handle).data[i] = static_cast<uint8_t>((i * 97u + 5u) & 0xffu);
    assert(transport.readback(frame, 0, frame.size) == 0);
    assert(kernel.vcnBoIos.size() == 2);
    assert(kernel.vcnBoIos[1].op == PHXN_VCN_BO_IO_BO_TO_STAGING);
    assert(kernel.vcnBoIos[1].bytes == frameBytes);
    for (uint64_t i = 0; i < frameBytes; i += 4099)
        assert(frame.cpu[i] == static_cast<uint8_t>((i * 97u + 5u) & 0xffu));

    transport.close();
    freeKernel(kernel);
}

// Stage 2 fallbacks and fail-closed boundaries.
void testDynamicFallbacksAndOptOut() {
    // 1. Kernel without the dynamic capability: explicit GPUVM_BO falls back to coherent once.
    {
        FakeKernel kernel;
        kernel.gpuVmAvailable = false;
        PhxBringupVcnTransport transport(std::make_unique<FakeOps>(kernel));
        UserClientConfig config = makeConfig();
        config.flags = PHXN_VCN_F_GPUVM_BO;
        assert(transport.open(config));
        assert(transport.coherentMc() && !transport.dynamicGpuVm());
        assert(transport.config().flags == PHXN_VCN_F_COHERENT_MC);
        assert(kernel.ctxCreateFlags.size() == 2);
        assert(kernel.ctxCreateFlags[0] == PHXN_VCN_F_GPUVM_BO);
        assert(kernel.ctxCreateFlags[1] == PHXN_VCN_F_COHERENT_MC);
        assert(!std::count(kernel.selectors.begin(), kernel.selectors.end(), PHXN_SEL_VCN_BO));
        transport.close();
        freeKernel(kernel);
    }
    // 2. Capability advertised but dynamic create answers flag-unknown: same coherent fallback.
    {
        FakeKernel kernel;
        kernel.gpuVmAvailable = true;
        kernel.gpuVmCreateFails = true;
        PhxBringupVcnTransport transport(std::make_unique<FakeOps>(kernel));
        UserClientConfig config = makeConfig();
        config.flags = PHXN_VCN_F_GPUVM_BO;
        assert(transport.open(config));
        assert(transport.coherentMc() && !transport.dynamicGpuVm());
        assert(kernel.ctxCreateFlags.size() == 2);
        assert(kernel.ctxCreateFlags[0] == PHXN_VCN_F_GPUVM_BO);
        assert(kernel.ctxCreateFlags[1] == PHXN_VCN_F_COHERENT_MC);
        transport.close();
        freeKernel(kernel);
    }
    // 3. Dynamic create resource refusal fails closed: no coherent/GPUVM retry, no BOs.
    for (int mode = 0; mode < 2; mode++) {
        FakeKernel kernel;
        kernel.gpuVmAvailable = true;
        if (mode == 0)
            kernel.gpuVmCreateNoResources = true;
        else
            kernel.gpuVmCreateIoNoResources = true;
        PhxBringupVcnTransport transport(std::make_unique<FakeOps>(kernel));
        UserClientConfig config = makeConfig();
        config.flags = PHXN_VCN_F_GPUVM_BO;
        assert(!transport.open(config));
        assert(!transport.isOpen());
        assert(kernel.ctxCreateFlags.size() == 1);
        assert(kernel.ctxCreateFlags[0] == PHXN_VCN_F_GPUVM_BO);
        assert(kernel.contextHandle == 0 && kernel.liveContexts == 0);
        assert(kernel.buffers.empty() && kernel.vcnBos.empty());
        assert(kernel.openedService.empty());
        freeKernel(kernel);
    }
    // 4. Env opt-out NVMTL_VCN_GPUVM=0 keeps the coherent path even when dynamic is available.
    {
        setenv("NVMTL_VCN_GPUVM", "0", 1);
        assert(!gpuVmModeEnvAllowed());
        FakeKernel kernel;
        kernel.gpuVmAvailable = true;
        PhxBringupVcnTransport transport(std::make_unique<FakeOps>(kernel));
        UserClientConfig config = makeConfig();
        config.flags = PHXN_VCN_F_GPUVM_BO;
        assert(transport.open(config));
        assert(transport.coherentMc() && !transport.dynamicGpuVm());
        assert(transport.config().flags == PHXN_VCN_F_COHERENT_MC);
        assert(kernel.ctxCreateFlags.size() == 1);
        assert(kernel.ctxCreateFlags[0] == PHXN_VCN_F_COHERENT_MC);
        assert(!std::count(kernel.selectors.begin(), kernel.selectors.end(), PHXN_SEL_VCN_BO));
        // And the lightweight capability probe respects the same opt-out.
        FakeOps ops(kernel);
        assert(!probeUserClientGpuVmBoWith(ops));
        transport.close();
        unsetenv("NVMTL_VCN_GPUVM");
        assert(gpuVmModeEnvAllowed());
        freeKernel(kernel);
    }
    // 5. A coherent decode request auto-prefers dynamic when the kernel advertises it.
    {
        FakeKernel kernel;
        kernel.gpuVmAvailable = true;
        kernel.gpuVmPoolBytes = 3ull << 30;
        PhxBringupVcnTransport transport(std::make_unique<FakeOps>(kernel));
        UserClientConfig config = makeConfig();
        config.flags = PHXN_VCN_F_COHERENT_MC;
        assert(transport.open(config));
        assert(transport.dynamicGpuVm() && !transport.coherentMc());
        assert(transport.config().flags == PHXN_VCN_F_GPUVM_BO);
        assert(kernel.ctxCreateFlags.size() == 1);
        assert(kernel.ctxCreateFlags[0] == PHXN_VCN_F_GPUVM_BO);
        transport.close();
        freeKernel(kernel);
    }
    // 6. Encoder contexts stay on the coherent path even when dynamic is advertised.
    {
        FakeKernel kernel;
        kernel.gpuVmAvailable = true;
        PhxBringupVcnTransport transport(std::make_unique<FakeOps>(kernel));
        UserClientConfig config = makeConfig();
        config.codedWidth = 1920;
        config.codedHeight = 1080;
        config.dpbSlots = phx_vcn::coherentDpbSlotsForStream(PHXN_VCN_CODEC_HVC1, 1920, 1080, 8, 4);
        config.flags = PHXN_VCN_F_COHERENT_MC | PHXN_VCN_F_ENCODE;
        assert(config.dpbSlots != 0);
        assert(transport.open(config));
        assert(transport.coherentMc() && !transport.dynamicGpuVm());
        assert(transport.config().flags == (PHXN_VCN_F_COHERENT_MC | PHXN_VCN_F_ENCODE));
        assert(kernel.ctxCreateFlags.size() == 1);
        assert(kernel.ctxCreateFlags[0] == (PHXN_VCN_F_COHERENT_MC | PHXN_VCN_F_ENCODE));
        assert(!std::count(kernel.selectors.begin(), kernel.selectors.end(), PHXN_SEL_VCN_BO));
        transport.close();
        freeKernel(kernel);
    }
    // 7. Capability probe: true only when HELLO grants GPUVMB and INFO advertises it.
    {
        FakeKernel kernel;
        kernel.gpuVmAvailable = true;
        kernel.gpuVmPoolBytes = 123456789ull;
        FakeOps ops(kernel);
        uint64_t pool = 0;
        assert(probeUserClientGpuVmBoWith(ops, &pool));
        assert(pool == 123456789ull);
        assert(kernel.contextHandle == 0 && kernel.liveContexts == 0);
        assert(kernel.openedService.empty());
        FakeKernel noCap;
        FakeOps noOps(noCap);
        assert(!probeUserClientGpuVmBoWith(noOps, &pool));
        assert(pool == 0);
        freeKernel(kernel);
        freeKernel(noCap);
    }
}

void testDynamicAllocationAndIoFailClosed() {
    // BO allocation refusal (NoResources) returns an empty Buffer without faulting the context;
    // a later allocation succeeds.
    {
        FakeKernel kernel;
        kernel.gpuVmAvailable = true;
        PhxBringupVcnTransport transport(std::make_unique<FakeOps>(kernel));
        UserClientConfig config = makeConfig();
        config.flags = PHXN_VCN_F_GPUVM_BO;
        assert(transport.open(config));
        kernel.gpuVmBoCreateNoResources = true;
        Transport::Buffer bad = transport.allocate(4096, 4096);
        assert(bad.handle == 0 && bad.cpu == nullptr && bad.va == 0);
        assert(transport.fault() == 0);
        kernel.gpuVmBoCreateNoResources = false;
        Transport::Buffer ok = transport.allocate(4096, 4096);
        assert(ok.handle != 0 && ok.cpu != nullptr);
        transport.release(ok);
        transport.close();
        freeKernel(kernel);
    }
    // Selector 131 failure faults and quarantines: release does not free; close reclaims.
    {
        FakeKernel kernel;
        kernel.gpuVmAvailable = true;
        PhxBringupVcnTransport transport(std::make_unique<FakeOps>(kernel));
        UserClientConfig config = makeConfig();
        config.flags = PHXN_VCN_F_GPUVM_BO;
        assert(transport.open(config));
        Transport::Buffer b = transport.allocate(4096, 4096);
        assert(b.handle != 0);
        kernel.gpuVmBoIoFails = true;
        memset(b.cpu, 0x44, static_cast<size_t>(b.size));
        transport.flushCpuWrites(b, 0, b.size);
        assert(transport.fault() != 0);
        assert(transport.readback(b, 0, b.size) == transport.fault());
        const size_t freedBefore = kernel.freedVcnBos.size();
        transport.release(b);
        assert(kernel.freedVcnBos.size() == freedBefore);   // quarantined, not freed
        transport.close();
        assert(kernel.freedVcnBos.size() >= freedBefore + 1);   // close reclaims it
        assert(kernel.contextHandle == 0 && kernel.liveContexts == 0);
        freeKernel(kernel);
    }
    // Selector 131 unsupported fails closed and faults (there is no selector-126 fallback).
    {
        FakeKernel kernel;
        kernel.gpuVmAvailable = true;
        PhxBringupVcnTransport transport(std::make_unique<FakeOps>(kernel));
        UserClientConfig config = makeConfig();
        config.flags = PHXN_VCN_F_GPUVM_BO;
        assert(transport.open(config));
        Transport::Buffer b = transport.allocate(4096, 4096);
        kernel.gpuVmBoIoUnsupported = true;
        memset(b.cpu, 0x55, static_cast<size_t>(b.size));
        transport.flushCpuWrites(b, 0, b.size);
        assert(transport.fault() != 0);
        transport.close();
        freeKernel(kernel);
    }
}

// The transport must never reference a DBG_* selector or the root-only firmware staging selector.
void testNoDebugOrStageFwReferences() {
    const char *path = "src/vcn/phx_vcn_userclient_transport.cpp";
    FILE *file = fopen(path, "rb");
    if (!file) {
        fprintf(stderr, "skip: %s not readable from this cwd\n", path);
        return;
    }
    // Scan code lines only; the file's header comment names the very symbols it must not call.
    std::string code;
    char line[4096];
    while (fgets(line, sizeof(line), file)) {
        const char *p = line;
        while (*p == ' ' || *p == '\t')
            p++;
        if (p[0] == '/' && (p[1] == '/' || p[1] == '*'))
            continue;
        if (p[0] == '*')
            continue;
        code.append(line);
    }
    fclose(file);

    const char *forbidden[] = {"PHXN_SEL_DBG", "DBG_VRAM", "DBG_PSP",   "DBG_WRITE",
                               "DBG_SMU",      "SEL_VCN_STAGE_FW", "STAGE_FW(125" };
    for (const char *token : forbidden)
        assert(code.find(token) == std::string::npos);
    assert(code.find("= 125") == std::string::npos);
    assert(code.find("100,") == std::string::npos);
}

} // namespace

int main() {
    testFallbackOrder();
    testGateOffFailsClosed();
    testFullLifecycle();
    testCoherentArenaPath();
    testDirectUploadPreservesShadowAndUploadsArena();
    testBulkCoherentFrameTransfer();
    testBulkFallsBackToArenaIo();
    testStagingGrowth4KP010Frame();
    testBulkUnalignedRange();
    testPoolQuerySeam();
    testSelectorPoolBudgetsAndWebKitSandboxFallback();
    testCoherentFallsBackToGpuVm();
    testCoherentResourceFailureFailsClosed();
    testCoherentOversizedRequestFailsClosed();
    testCoherentPoolFitsRequiredStreams();
    testVp9Av1_1080p128MiBAcceptanceAndOom();
    testCoherentPlannerRefusesOversized();
    testDynamicGpuVmLifecycle();
    testDynamic4KMain10SurfaceBO();
    testDynamicFallbacksAndOptOut();
    testDynamicAllocationAndIoFailClosed();
    testTimeoutQuarantinesBuffers();
    testInvalidRequests();
    testConfigValidation();
    testProbeIsLightweight();
    testIbSignatureMatchesUnifiedRing();
    testNoDebugOrStageFwReferences();
    printf("test_phx_vcn_userclient_transport: all checks passed\n");
    return 0;
}
