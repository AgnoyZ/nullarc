/*
 * NullArc Item 328 - dedicated strict native standalone build configuration.
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 NullArc Contributors
 *
 * Force-included ONLY by tools/item328_native_standalone/build_strict.sh.
 * The default production build (src/nmplugin/build.sh) does not include this
 * file and does not define NVMTL_NATIVE_STANDALONE, so default compilation and
 * runtime behaviour remain byte-for-byte unchanged.
 *
 * With NVMTL_NATIVE_STANDALONE == 1 the production Objective-C umbrella and
 * Vulkan loader translation unit compile out the metal2vulkan translator,
 * Vulkan/Turnip ICD loader, NVK SASS dispatch dlopen, air-opt subprocess and
 * libLLVM/GPUCompiler cold-decode/GL-lowering dlopen edges. The strict paths
 * fail closed and the production strict AIR gateway/compile/native loader
 * remains the only AIR path. No forbidden library is hidden, statically
 * bundled, renamed, stubbed, or replaced with a legacy fallback.
 */
#ifndef NULLARC_ITEM328_STRICT_CONFIG_H
#define NULLARC_ITEM328_STRICT_CONFIG_H

#ifndef NVMTL_NATIVE_STANDALONE
#define NVMTL_NATIVE_STANDALONE 1
#endif

#if NVMTL_NATIVE_STANDALONE != 1
#error "strict_config.h requires NVMTL_NATIVE_STANDALONE == 1"
#endif

#endif /* NULLARC_ITEM328_STRICT_CONFIG_H */
