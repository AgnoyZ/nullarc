/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * Contract version shared by every on-disk cache the driver owns.
 *
 * Bump this whenever the meaning of a cached blob changes even though its
 * cache key does not: the AIR->LLVM-IR reader, the loop-unroll pipeline, the
 * AIR->SPIR-V translator's contract, or the cache record layout.  The value is
 * part of the AIR text cache file name and of the Mesa shader disk cache
 * version, so a bump makes every older entry unreachable (and disposable)
 * rather than silently reusable.
 */
#ifndef NVMTL_CACHE_VERSION_H
#define NVMTL_CACHE_VERSION_H

#define NVMTL_CACHE_CONTRACT_VERSION "a1"

#endif /* NVMTL_CACHE_VERSION_H */
