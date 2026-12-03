// SPDX-License-Identifier: MIT
// PhxV2Backend.h — the shell-facing extensions of backend_iokit.cpp.
//
// The phx_os_* contract (os_iface.h) is closed at 20 primitives and stays that way: these are not contract
// primitives, they are the three things only an IOKit owner can do -- hand the backend its BAR5 window and the
// boot-args map, name the ring's read-back address for the WC drain, and lend the shell the IOMemoryDescriptor
// behind a phx_os_mem for clientMemoryForType. Declared here, implemented in core/backend_iokit.cpp next to the
// contract so the same file owns every kernel object the shell hands out.
#pragma once

#include <IOKit/IOMemoryDescriptor.h>

#include "../core/os_iface.h"

extern "C" {
// start(): the BAR5 dword window, the HDP flush dword, and a COPY of the boot_args EFI map.
void phx_os_iokit_attach(phx_os_ctx *c, volatile uint32_t *mmio, uint64_t dwords, uint32_t hdpFlushDword);
// Every submission: the ring's kernel address the WC drain reads back (PHX_OS_CACHE_WC_DRAIN).
void phx_os_iokit_set_ring(phx_os_ctx *c, volatile uint32_t *ringBase);
// clientMemoryForType: the descriptor behind a BO, retained for the caller (NULL when the kind has none).
IOMemoryDescriptor *phx_os_iokit_mem_descriptor(phx_os_ctx *c, phx_os_mem *m);
// Surface sharing (selector 23): a page-aligned window of an in-kernel descriptor the shell obtained from an
// IOSurface it authorized under the calling task. The subrange retains the parent; free() releases the chain.
int phx_os_iokit_mem_from_descriptor(phx_os_ctx *c, IOMemoryDescriptor *md, uint64_t offset, uint64_t bytes,
                                     phx_os_mem **out);
// write-combining windows over a physical range (the UMA pool's zeroing / S4 copies).
void *phx_os_iokit_wc_map(phx_os_ctx *c, uint64_t phys, uint64_t bytes, IOMemoryMap **mapOut);
void phx_os_iokit_wc_unmap(phx_os_ctx *c, IOMemoryMap *map);
}
