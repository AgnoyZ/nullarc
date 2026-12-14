// SPDX-License-Identifier: MIT
// test_mesa_shared_noexec.cpp — offline CPU stand-in for the production GEMVA map entry.
//
// The live 4dfbbc5 trial showed the canonical selector-23 Shared BO reaching the kext with flags 0xe, so
// BoTable::map() refused it Unsupported (a shared plane may never be executable) and ARM could only answer
// StaleHandle. This stand-in models the exact production chain at the point the flags are formed:
//
//   radv_amdgpu_winsys_bo_from_ptr -> ac_drm_create_bo_from_user_mem (nominated handle)
//       -> ac_drm_bo_is_external -> radv_amdgpu_bo_va_op -> ac_drm_bo_va_op_raw -> GEMVA selector
//
// and records what would reach the selector: the same handle, offset 0, the imported size, the real render VA,
// and the permission bits. It also models the failure path (fallback drops the wrapper, no shared ownership) and
// the ordinary-object paths that must NOT change. No Mesa build, no IOKit, no GPU.
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <vector>

// Linux UAPI values (include/drm-uapi/amdgpu_drm.h), mirrored because this test is standalone.
enum : uint64_t {
    VM_PAGE_READABLE = 1ull << 1,     // 0x2
    VM_PAGE_WRITEABLE = 1ull << 2,    // 0x4
    VM_PAGE_EXECUTABLE = 1ull << 3,   // 0x8
};
enum : uint32_t { RADEON_FLAG_READ_ONLY = 1u << 1 };
enum : uint32_t { VA_OP_MAP = 0, VA_OP_UNMAP = 1 };

struct GemVaCall {
    uint32_t bo_handle;
    uint64_t offset;
    uint64_t size;
    uint64_t addr;
    uint64_t flags;
    uint32_t op;
    bool external;
};

struct FakeCore {
    uint32_t nominated_handle = 0;   // the EXISTING kext Shared BO EXPORT returned (0: no nomination)
    uint32_t host_handle = 900;      // a freshly minted Host BO
    std::vector<GemVaCall> gemva;
    bool bo_freed = false;
    bool shared_owned = false;       // the plugin only records ownership after a successful wrap
    int map_failure = 0;             // 0: the GEMVA selector accepts
};

// radv_amdgpu_bo_va_op's permission rule (the production function this stands in for).
static uint64_t va_permissions(bool external, uint32_t bo_flags) {
    uint64_t flags = VM_PAGE_READABLE;
    if (!external)
        flags |= VM_PAGE_EXECUTABLE;
    if (!(bo_flags & RADEON_FLAG_READ_ONLY))
        flags |= VM_PAGE_WRITEABLE;
    return flags;
}

// ac_drm_bo_va_op_raw / the Darwin GEMVA selector. It records the call and applies the refusal.
static int gemva_selector(FakeCore *core, uint32_t handle, uint64_t offset, uint64_t size, uint64_t addr,
                          uint64_t flags, uint32_t op, bool external) {
    core->gemva.push_back({handle, offset, size, addr, flags, op, external});
    return core->map_failure;
}

// One production import + map. A nomination consumes the canonical Shared BO; a miss mints a Host BO.
static int import_and_map(FakeCore *core, uint64_t size, uint64_t va, uint32_t bo_flags, bool nominated,
                          bool *external_out) {
    const uint32_t kms = nominated ? core->nominated_handle : core->host_handle;
    const bool external = nominated && core->nominated_handle != 0;
    *external_out = external;
    if (gemva_selector(core, kms, 0, size, va, va_permissions(external, bo_flags), VA_OP_MAP, external)) {
        core->bo_freed = true;   // the wrapper is dropped; an external kext BO itself survives via selector-23
        core->shared_owned = false;
        return -1;
    }
    if (external)
        core->shared_owned = true;   // only a successful wrap can carry the Shared grant
    return 0;
}

static void testCanonicalSharedIsNonExec() {
    FakeCore c;
    c.nominated_handle = 42;
    bool external = false;
    const uint64_t size = 950272, va = 0x7f0000000000ull;
    assert(import_and_map(&c, size, va, 0, /*nominated=*/true, &external) == 0);
    assert(external);
    assert(c.gemva.size() == 1);
    const GemVaCall &g = c.gemva[0];
    assert(g.bo_handle == 42);            // the SAME nominated kext handle reached the selector
    assert(g.offset == 0);
    assert(g.size == size);               // the page-aligned import span, not the visible end
    assert(g.addr == va);                 // the resource's real render VA
    assert(g.op == VA_OP_MAP);
    assert(g.flags == (VM_PAGE_READABLE | VM_PAGE_WRITEABLE));   // 0x6: read/write, NO exec
    assert((g.flags & VM_PAGE_EXECUTABLE) == 0);
    assert(c.shared_owned);
    std::puts("[PASS] canonical Shared BO maps handle/VA/size unchanged with read+write and no EXEC");
}

static void testOrdinaryObjectsKeepExec() {
    FakeCore c;
    bool external = true;
    // Ordinary host import (no nomination): a Host BO, full data permissions, exec retained.
    assert(import_and_map(&c, 4096, 0x10000, 0, /*nominated=*/false, &external) == 0);
    assert(!external);
    assert(c.gemva.back().bo_handle == 900);
    assert(c.gemva.back().flags == (VM_PAGE_READABLE | VM_PAGE_WRITEABLE | VM_PAGE_EXECUTABLE));   // 0xe
    // A read-only ordinary object keeps EXEC and loses WRITE: it is still code-capable.
    assert(import_and_map(&c, 4096, 0x20000, RADEON_FLAG_READ_ONLY, /*nominated=*/false, &external) == 0);
    assert(c.gemva.back().flags == (VM_PAGE_READABLE | VM_PAGE_EXECUTABLE));   // 0xa
    assert((c.gemva.back().flags & VM_PAGE_EXECUTABLE) != 0);
    // A dma-buf import is ordinary too.
    assert(import_and_map(&c, 8192, 0x30000, 0, /*nominated=*/false, &external) == 0);
    assert(c.gemva.back().flags == (VM_PAGE_READABLE | VM_PAGE_WRITEABLE | VM_PAGE_EXECUTABLE));
    std::puts("[PASS] ordinary Host/read-only/dma-buf objects keep their read/write/exec permissions");
}

static void testNoExecForEveryExternalMap() {
    FakeCore c;
    c.nominated_handle = 77;
    bool external = false;
    // Every VA operation on the wrapper carries the external flag, so no map can regain EXEC.
    for (uint64_t va : {0x10000ull, 0x20000ull, 0x300000000ull})
        assert(import_and_map(&c, 65536, va, 0, true, &external) == 0);
    for (const GemVaCall &g : c.gemva) {
        assert(g.external && g.bo_handle == 77);
        assert((g.flags & VM_PAGE_EXECUTABLE) == 0);
        assert((g.flags & VM_PAGE_READABLE) && (g.flags & VM_PAGE_WRITEABLE));
    }
    std::puts("[PASS] no external map can request EXEC, at any VA or reuse");
}

static void testFailureFallsBackWithoutOwnership() {
    FakeCore c;
    c.nominated_handle = 55;
    c.map_failure = 1;
    bool external = false;
    assert(import_and_map(&c, 950272, 0x40000, 0, /*nominated=*/true, &external) == -1);
    assert(external);
    assert(c.bo_freed);          // the wrapper was dropped
    assert(!c.shared_owned);     // no successful Shared ticket/ownership
    assert(c.gemva.size() == 1 && c.gemva[0].bo_handle == 55);
    // The existing fallback then imports the same pages as an ordinary Host BO, which is allowed to be exec.
    c.map_failure = 0;
    assert(import_and_map(&c, 950272, 0x40000, 0, /*nominated=*/false, &external) == 0);
    assert(!external && !c.shared_owned);
    assert(c.gemva.back().bo_handle == 900);
    assert(c.gemva.back().flags == (VM_PAGE_READABLE | VM_PAGE_WRITEABLE | VM_PAGE_EXECUTABLE));
    std::puts("[PASS] a refused external map drops the wrapper and ownership; the Host BO fallback still works");
}

static void testNullHandleIsInternal() {
    // PRT/clear operations carry no BO handle; their internal flags are passed through untouched and no permission
    // rewrite happens. A handle present always goes through the rule above.
    const auto raw = [](uint32_t bo_handle, bool external, uint64_t internal_flags, uint32_t bo_flags) {
        return bo_handle ? va_permissions(external, bo_flags) : internal_flags;
    };
    assert(raw(0, false, 1ull << 4, 0) == (1ull << 4));
    assert(raw(0, true, 1ull << 4, 0) == (1ull << 4));
    assert(raw(42, true, 1ull << 4, 0) == (VM_PAGE_READABLE | VM_PAGE_WRITEABLE));
    std::puts("[PASS] a handle-less PRT/clear operation keeps its internal flags");
}

int main() {
    std::puts("=== Mesa canonical Shared BO non-exec mapping (offline CPU stand-in) ===");
    testCanonicalSharedIsNonExec();
    testOrdinaryObjectsKeepExec();
    testNoExecForEveryExternalMap();
    testFailureFallsBackWithoutOwnership();
    testNullHandleIsInternal();
    std::puts("=== all Shared-BO mapping tests PASSED ===");
    return 0;
}
