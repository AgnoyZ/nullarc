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

} // namespace vcn
} // namespace phx
