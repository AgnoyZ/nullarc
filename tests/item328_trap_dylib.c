/*
 * NullArc Item 328 - negative-test trap dylib for forbidden legacy fallback.
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 NullArc Contributors
 *
 * Built by tests/test_item328_native_standalone.py only into a temporary trap
 * directory under forbidden legacy names (libvulkan_radeon.dylib, libLLVM.dylib,
 * libnvmtl_translate.dylib, ...). Its constructor appends a marker line if the
 * strict artifact ever loads it. This is a test trap, never production code.
 */
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

__attribute__((constructor)) static void item328_trap_ctor(void)
{
    const char *marker = getenv("ITEM328_TRAP_MARKER");
    if (!marker || !*marker) return;
    int fd = open(marker, O_WRONLY | O_CREAT | O_APPEND, 0600);
    if (fd < 0) return;
    (void)write(fd, "TRAP_LOADED\n", 12u);
    close(fd);
}
