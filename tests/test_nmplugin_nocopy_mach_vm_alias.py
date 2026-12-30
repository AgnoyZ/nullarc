#!/usr/bin/env python3
"""Offline ASan/UBSan + static contract regression for newBufferWithBytesNoCopy: Mach VM alias safety.

Verifies:
  1. Static wiring contracts in NVMTLObjects.h, NVMTLDevice_contract.m, NVMTLObjects.m, NVMTLEventSync.m:
     - Private mach_vm_remap(copy=FALSE) alias pinned in newBufferWithBytesNoCopy: and unmapped in -dealloc
       before invoking _hostDealloc;
     - nvmtl_buffer_sync_in reads _hostSyncPtr (with mach_vm_read_overwrite fallback);
     - nvmtl_buffer_sync_out guards against read-only VM_PROT_READ mappings (e.g. cross-process CA::Render::Shmem);
     - -[NVMTLCommandBuffer nvmtlAdvancePart] syncs copyInputs BEFORE -[self nvmtlMarkScheduled].
  2. Live Darwin Mach VM execution under ASan/UBSan:
     - Simulates cross-process read-only CA::Render::Shmem mapped via mach_make_memory_entry_64 + mach_vm_map;
     - Verifies live write coherency prior to client unmap, followed by full 15.87 MB copy after
       CA::Render::Shmem::~Shmem() calls mach_vm_deallocate() on the client's virtual range;
     - Verifies unaligned sub-page heap range aliasing and clean mach_vm_deallocate teardown.
"""

from __future__ import annotations

import pathlib
import subprocess
import sys
import tempfile

ROOT = pathlib.Path(__file__).resolve().parent.parent

C_HARNESS = r"""
#include <assert.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    void *host_ptr;
    size_t host_len;
    void *host_sync_ptr;
    uint64_t remap_base;
    uint64_t remap_size;
    int remap_prot;
} mock_buf_t;

static void pin_host_alias(mock_buf_t *b, void *ptr, size_t len) {
    if (!b || !ptr || !len || !vm_page_size) return;
    const mach_vm_size_t pmask = (mach_vm_size_t)vm_page_size - 1u;
    const mach_vm_size_t poff  = (mach_vm_size_t)((uintptr_t)ptr & pmask);
    if ((uint64_t)len > UINT64_MAX - (uint64_t)poff - (uint64_t)pmask) return;
    const mach_vm_address_t src_page = (mach_vm_address_t)((uintptr_t)ptr - (uintptr_t)poff);
    const mach_vm_size_t map_size    = ((mach_vm_size_t)len + poff + pmask) & ~pmask;
    mach_vm_address_t dst_page = 0;
    vm_prot_t cur_prot = 0, max_prot = 0;
    const kern_return_t kr = mach_vm_remap(mach_task_self(), &dst_page, map_size, 0,
                                           VM_FLAGS_ANYWHERE, mach_task_self(), src_page,
                                           FALSE, &cur_prot, &max_prot, VM_INHERIT_NONE);
    if (kr == KERN_SUCCESS && dst_page) {
        if (cur_prot & VM_PROT_READ) {
            b->remap_base    = (uint64_t)dst_page;
            b->remap_size    = (uint64_t)map_size;
            b->remap_prot    = (int)cur_prot;
            b->host_sync_ptr = (void *)((uintptr_t)dst_page + (uintptr_t)poff);
        } else {
            (void)mach_vm_deallocate(mach_task_self(), dst_page, map_size);
        }
    }
}

static void unpin_host_alias(mock_buf_t *b) {
    if (b->remap_base && b->remap_size) {
        assert(mach_vm_deallocate(mach_task_self(),
                                  (mach_vm_address_t)b->remap_base,
                                  (mach_vm_size_t)b->remap_size) == KERN_SUCCESS);
    }
    b->host_sync_ptr = NULL;
    b->remap_base = 0;
    b->remap_size = 0;
    b->remap_prot = 0;
}

int main(void) {
    /* 1. Cross-process read-only CA::Render::Shmem (15,876,096 bytes) unmapped before async sync_in */
    const mach_vm_size_t len = 15876096;
    mach_vm_address_t producer = 0;
    assert(mach_vm_allocate(mach_task_self(), &producer, len, VM_FLAGS_ANYWHERE) == KERN_SUCCESS);
    memset((void *)producer, 0x5A, (size_t)len);
    ((uint32_t *)producer)[0] = 0xDEADBEEFu;
    ((uint32_t *)producer)[(len / 4) - 1] = 0xCAFEBABEu;

    memory_object_size_t entry_size = len;
    mach_port_t mem_entry = MACH_PORT_NULL;
    assert(mach_make_memory_entry_64(mach_task_self(), &entry_size, producer,
                                     VM_PROT_READ, &mem_entry, MACH_PORT_NULL) == KERN_SUCCESS);

    mach_vm_address_t ws_shmem = 0;
    assert(mach_vm_map(mach_task_self(), &ws_shmem, len, 0, VM_FLAGS_ANYWHERE,
                       mem_entry, 0, FALSE, VM_PROT_READ, VM_PROT_READ, VM_INHERIT_NONE) == KERN_SUCCESS);

    mock_buf_t b = {0};
    b.host_ptr = (void *)ws_shmem;
    b.host_len = (size_t)len;
    pin_host_alias(&b, b.host_ptr, b.host_len);
    assert(b.host_sync_ptr != NULL);
    assert((b.remap_prot & VM_PROT_READ) != 0);
    assert((b.remap_prot & VM_PROT_WRITE) == 0);

    /* Producer writes before teardown must remain coherent through copy=FALSE shared vm_object */
    ((uint32_t *)producer)[100] = 0x12345678u;

    /* Allocate destination before unmapping ws_shmem so malloc/ASan cannot reuse ws_shmem's VA */
    uint32_t *dst = (uint32_t *)malloc((size_t)len);
    assert(dst != NULL);

    /* Simulate CA::Render::Shmem::~Shmem() on render-server thread unmapping ws_shmem */
    assert(mach_vm_deallocate(mach_task_self(), ws_shmem, len) == KERN_SUCCESS);
    assert(mach_port_deallocate(mach_task_self(), mem_entry) == KERN_SUCCESS);
    assert(mach_vm_deallocate(mach_task_self(), producer, len) == KERN_SUCCESS);

    /* Also verify mach_vm_read_overwrite fail-closed behavior on an unmapped address (zero SIGSEGV) */
    dst[0] = 0x11223344u;
    mach_vm_size_t got = 0;
    kern_return_t rkr = mach_vm_read_overwrite(mach_task_self(), ws_shmem, 4096,
                                               (mach_vm_address_t)dst, &got);
    assert(rkr != KERN_SUCCESS);
    assert(dst[0] == 0x11223344u);

    /* Simulate nvmtl.execution running nvmtl_buffer_sync_in after client unmap */
    memcpy(dst, b.host_sync_ptr, b.host_len);
    assert(dst[0] == 0xDEADBEEFu);
    assert(dst[100] == 0x12345678u);
    assert(dst[(len / 4) - 1] == 0xCAFEBABEu);

    unpin_host_alias(&b);
    free(dst);

    /* 2. Sub-page unaligned read-write heap buffer alias & writeback */
    uint8_t *raw = (uint8_t *)malloc(8192);
    assert(raw != NULL);
    uint8_t *unaligned = raw + 137;
    for (size_t i = 0; i < 4096; i++) unaligned[i] = (uint8_t)(i & 0xFFu);
    mock_buf_t hb = {0};
    pin_host_alias(&hb, unaligned, 4096);
    assert(hb.host_sync_ptr != NULL);
    assert((hb.remap_prot & (VM_PROT_READ | VM_PROT_WRITE)) == (VM_PROT_READ | VM_PROT_WRITE));
    unaligned[511] = 0xEEu;
    assert(((uint8_t *)hb.host_sync_ptr)[511] == 0xEEu);
    ((uint8_t *)hb.host_sync_ptr)[1023] = 0x77u;
    assert(unaligned[1023] == 0x77u);
    unpin_host_alias(&hb);
    free(raw);

    return 0;
}
"""


def verify_static_contracts() -> None:
    hdr = (ROOT / "src/nmplugin/NVMTLObjects.h").read_text(encoding="utf-8")
    contract = (ROOT / "src/nmplugin/NVMTLDevice_contract.m").read_text(encoding="utf-8")
    objs = (ROOT / "src/nmplugin/NVMTLObjects.m").read_text(encoding="utf-8")
    evsync = (ROOT / "src/nmplugin/NVMTLEventSync.m").read_text(encoding="utf-8")

    for tok in ("_hostSyncPtr", "_hostRemapBase", "_hostRemapSize", "_hostRemapProt"):
        assert tok in hdr, f"NVMTLObjects.h missing {tok}"

    assert "nvmtl_buffer_pin_host_alias" in contract, "NVMTLDevice_contract.m missing pin helper"
    assert "mach_vm_remap(" in contract, "NVMTLDevice_contract.m missing mach_vm_remap"

    dealloc_idx = objs.index("if (_hostRemapBase && _hostRemapSize)")
    host_cb_idx = objs.index("if (_hostDealloc)", dealloc_idx)
    assert dealloc_idx < host_cb_idx, "remap alias must be unmapped before _hostDealloc runs"
    assert "mach_vm_read_overwrite(" in objs, "nvmtl_buffer_sync_in missing mach_vm_read_overwrite fallback"
    assert "VM_PROT_WRITE" in objs, "nvmtl_buffer_sync_out missing VM_PROT_WRITE guard"
    assert "bb->_hostSyncPtr ? bb->_hostSyncPtr : [bb contents]" in objs, "nvmtl_buftex_bytes missing _hostSyncPtr"

    adv_start = evsync.index("- (BOOL)nvmtlAdvancePart")
    adv_body = evsync[adv_start:adv_start + 2600]
    else_idx = adv_body.index("nvmtl_prepare_submission_copies(part);")
    sync_idx = adv_body.index("for (NVMTLBuffer *buffer in part->copyInputs) nvmtl_buffer_sync_in(buffer);", else_idx)
    sched_idx = adv_body.index("[self nvmtlMarkScheduled];", else_idx)
    assert sync_idx < sched_idx, "nvmtlAdvancePart must sync copyInputs BEFORE nvmtlMarkScheduled"


def run_mach_vm_harness() -> None:
    if sys.platform != "darwin":
        print("test_nmplugin_nocopy_mach_vm_alias: non-Darwin host, skipping Mach VM execution")
        return
    with tempfile.TemporaryDirectory() as td:
        c_path = pathlib.Path(td) / "harness.c"
        bin_path = pathlib.Path(td) / "harness"
        c_path.write_text(C_HARNESS, encoding="utf-8")
        subprocess.run(
            [
                "xcrun", "clang", "-std=c11", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
                "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                str(c_path), "-o", str(bin_path),
            ],
            check=True,
        )
        subprocess.run([str(bin_path)], check=True)


def main() -> None:
    verify_static_contracts()
    run_mach_vm_harness()
    print("test_nmplugin_nocopy_mach_vm_alias: PASS")


if __name__ == "__main__":
    main()
