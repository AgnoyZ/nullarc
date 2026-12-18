// SPDX-License-Identifier: MIT
// vcn_vm.cpp — see vcn_vm.h. Pure fixed-capacity interval allocator; no OS calls, no STL.
#include "vcn_vm.h"

namespace phx {
namespace vcn {

namespace {
bool isPow2(uint64_t v) { return v != 0 && (v & (v - 1ull)) == 0; }

uint64_t alignUp(uint64_t v, uint64_t a) {
    if (a == 0 || v > UINT64_MAX - (a - 1ull)) return 0;
    return (v + a - 1ull) & ~(a - 1ull);
}
} // namespace

Status VcnVaAllocator::alloc(uint64_t bytes, uint64_t alignment, uint64_t *vaOut) {
    if (!vaOut) return Status::BadArgument;
    *vaOut = 0;
    if (bytes == 0 || alignment > (2ull << 20) || (alignment != 0 && (alignment < kVcnGpuVmPageBytes || !isPow2(alignment))))
        return Status::BadArgument;
    const uint64_t align = alignment ? alignment : kVcnGpuVmPageBytes;
    const uint64_t rounded = alignUp(bytes, kVcnGpuVmPageBytes);
    if (rounded == 0 || rounded > kVcnGpuVmVaBytes) return Status::BadArgument;
    uint32_t freeIdx = kVcnGpuVmMaxAllocs;
    for (uint32_t i = 0; i < kVcnGpuVmMaxAllocs; i++) {
        if (!records_[i].used) {
            freeIdx = i;
            break;
        }
    }
    if (freeIdx == kVcnGpuVmMaxAllocs) return Status::NoResources;

    uint64_t cand = alignUp(kVcnGpuVmVaBase, align);
    if (cand == 0) return Status::BadArgument;
    for (;;) {
        if (cand < kVcnGpuVmVaBase || cand >= kVcnGpuVmVaBase + kVcnGpuVmVaBytes) return Status::NoResources;
        if (rounded > kVcnGpuVmVaBase + kVcnGpuVmVaBytes - cand) return Status::NoResources;
        const uint64_t candEnd = cand + rounded;
        bool overlap = false;
        uint64_t next = cand;
        for (uint32_t i = 0; i < kVcnGpuVmMaxAllocs; i++) {
            const Record &r = records_[i];
            if (!r.used) continue;
            const uint64_t rEnd = r.va + r.bytes;
            if (cand < rEnd && r.va < candEnd) {
                overlap = true;
                if (rEnd > next) next = rEnd;
            }
        }
        if (!overlap) break;
        const uint64_t advanced = alignUp(next, align);
        if (advanced == 0 || advanced <= cand) return Status::NoResources;
        cand = advanced;
    }
    records_[freeIdx] = Record{true, cand, rounded};
    usedBytes_ += rounded;
    liveCount_++;
    *vaOut = cand;
    return Status::Ok;
}

Status VcnVaAllocator::free(uint64_t va, uint64_t bytes) {
    if (va == 0 || bytes == 0 || (va & (kVcnGpuVmPageBytes - 1ull)) ||
        (bytes & (kVcnGpuVmPageBytes - 1ull)))
        return Status::BadArgument;
    for (uint32_t i = 0; i < kVcnGpuVmMaxAllocs; i++) {
        Record &r = records_[i];
        if (r.used && r.va == va && r.bytes == bytes) {
            usedBytes_ -= r.bytes;
            liveCount_--;
            r = Record{};
            return Status::Ok;
        }
    }
    return Status::NotFound;
}

void VcnVaAllocator::reset() {
    for (uint32_t i = 0; i < kVcnGpuVmMaxAllocs; i++) records_[i] = Record{};
    usedBytes_ = 0;
    liveCount_ = 0;
}

Status resolveHighUmaMcIdentityVa(uint64_t fbMcBase, uint64_t fbSize, uint64_t vramOffset,
                                  uint64_t mcBase, uint64_t bytes, uint64_t align, uint64_t *vaOut) {
    if (!vaOut) return Status::BadArgument;
    *vaOut = 0;
    if (!fbMcBase || !fbSize || !bytes || (bytes & (kVcnGpuVmPageBytes - 1ull)))
        return Status::BadArgument;
    const uint64_t effAlign = align ? align : kVcnGpuVmPageBytes;
    if (effAlign < kVcnGpuVmPageBytes || effAlign > (2ull << 20) || !isPow2(effAlign))
        return Status::BadArgument;
    static constexpr uint64_t kVaLimit = 1ull << 48;
    if (fbMcBase >= kVaLimit || fbSize > kVaLimit - fbMcBase) return Status::BadArgument;
    if (vramOffset >= fbSize || bytes > fbSize - vramOffset) return Status::BadArgument;
    const uint64_t expectedMc = fbMcBase + vramOffset;
    if (mcBase != expectedMc) return Status::BadArgument;
    if ((mcBase & (effAlign - 1ull)) != 0) return Status::BadArgument;
    *vaOut = mcBase;
    return Status::Ok;
}

void TimeoutDiagLatch::record(uint32_t seq, uint32_t rptr, uint32_t wptr, uint32_t status, uint32_t vcpu,
                              uint32_t pwr, uint32_t mmhubFault, uint64_t mmhubAddr) {
    __atomic_store_n(&seq_, seq, __ATOMIC_RELAXED);
    __atomic_store_n(&rptr_, rptr, __ATOMIC_RELAXED);
    __atomic_store_n(&wptr_, wptr, __ATOMIC_RELAXED);
    __atomic_store_n(&status_, status, __ATOMIC_RELAXED);
    __atomic_store_n(&vcpu_, vcpu, __ATOMIC_RELAXED);
    __atomic_store_n(&pwr_, pwr, __ATOMIC_RELAXED);
    __atomic_store_n(&mmhubFault_, mmhubFault, __ATOMIC_RELAXED);
    __atomic_store_n(&mmhubAddr_, mmhubAddr, __ATOMIC_RELAXED);
    __atomic_store_n(&valid_, 1u, __ATOMIC_RELEASE);
}

TimeoutDiagSnapshot TimeoutDiagLatch::snapshot() const {
    TimeoutDiagSnapshot s{};
    if (__atomic_load_n(&valid_, __ATOMIC_ACQUIRE) == 0u) return s;
    s.valid = true;
    s.seq = __atomic_load_n(&seq_, __ATOMIC_RELAXED);
    s.rptr = __atomic_load_n(&rptr_, __ATOMIC_RELAXED);
    s.wptr = __atomic_load_n(&wptr_, __ATOMIC_RELAXED);
    s.status = __atomic_load_n(&status_, __ATOMIC_RELAXED);
    s.vcpu = __atomic_load_n(&vcpu_, __ATOMIC_RELAXED);
    s.pwr = __atomic_load_n(&pwr_, __ATOMIC_RELAXED);
    s.mmhubFault = __atomic_load_n(&mmhubFault_, __ATOMIC_RELAXED);
    s.mmhubAddr = __atomic_load_n(&mmhubAddr_, __ATOMIC_RELAXED);
    return s;
}

void TimeoutDiagLatch::reset() {
    __atomic_store_n(&valid_, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&seq_, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&rptr_, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&wptr_, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&status_, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&vcpu_, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&pwr_, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&mmhubFault_, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&mmhubAddr_, 0ull, __ATOMIC_RELAXED);
}

} // namespace vcn
} // namespace phx
