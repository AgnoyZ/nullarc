/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_g2_standalone_gate.h - Item 301 PR1 / Item 302 stage 1: pure-C contract
 * for the default-OFF NVMTL_RENDER_G2_STANDALONE gate.
 *
 * This header intentionally has no runtime caller yet. It pins the standalone
 * opt-in contract before any device/pipeline/decoder wiring exists:
 *   1. NVMTL_RENDER_G2_STANDALONE must be exact "1" (unset/"0"/"yes"/wildcards fail).
 *   2. The complete existing G2 opt-in contract must hold (nvmtl_g2_runtime_parse_gate()).
 *   3. Critical display/compositor processes are refused even with an explicit name.
 *   4. The gate is never auto-enabled by nvmtl_native_optin_apply() (no defaults entry).
 *
 * Pure C11, no getenv, no allocation, no I/O, no Vulkan/LLVM/IOKit includes.
 */
#ifndef NVMTL_G2_STANDALONE_GATE_H
#define NVMTL_G2_STANDALONE_GATE_H

#include <string.h>

#include "nvmtl_native_optin.h"
#include "nvmtl_native_render_g2_runtime.h"

#ifdef __cplusplus
extern "C" {
#endif

#define NVMTL_G2_ENV_STANDALONE "NVMTL_RENDER_G2_STANDALONE"

typedef struct {
    nvmtl_g2_runtime_gate g2;                   /* full existing G2 opt-in snapshot */
    int                   standalone_requested; /* 1 iff NVMTL_RENDER_G2_STANDALONE == exact "1" */
    int                   critical_process;     /* 1 iff process is a critical display/compositor task */
    int                   active;               /* 1 iff g2.active && requested && !critical_process */
    char                  process[NVMTL_G1_MAX_PROC_NAME];
} nvmtl_g2_standalone_gate;

/* Exact "1" only; NULL, empty, whitespace, "true", "yes", "all", "*" all fail closed. */
static inline int nvmtl_g2_standalone_exact_one(const char *value)
{
    return (value && value[0] == '1' && value[1] == '\0') ? 1 : 0;
}

/* Pure parser: no getenv, no allocation, no I/O.
 *
 * out->g2 always receives the unmodified existing G2 gate snapshot. out->active is
 * the standalone gate decision and never changes the existing G2 runtime path:
 * the caller must opt in explicitly. When inactive, returns 0. When active, returns 1.
 * Critical display/compositor identities (nvmtl_native_optin_critical_process) are
 * refused even when standalone_env is exact "1" and the process is allowlisted. */
static inline int nvmtl_g2_standalone_parse_gate(const char *progname,
                                                 const char *backend_env,
                                                 const char *allow_proc_env,
                                                 const char *kill_switch_env,
                                                 const char *g2_env,
                                                 const char *g2_enable_env,
                                                 const char *standalone_env,
                                                 nvmtl_g2_standalone_gate *out)
{
    if (!out) return 0;
    memset(out, 0, sizeof *out);

    const int g2_active = nvmtl_g2_runtime_parse_gate(progname, backend_env, allow_proc_env,
                                                      kill_switch_env, g2_env, g2_enable_env,
                                                      &out->g2);
    memcpy(out->process, out->g2.process, sizeof out->process);
    if (!out->process[0]) memcpy(out->process, "unknown", 8u);

    const int has_identity = (progname && progname[0]) ? 1 : 0;
    out->standalone_requested = nvmtl_g2_standalone_exact_one(standalone_env);
    out->critical_process = nvmtl_native_optin_critical_process(has_identity ? out->process : "");
    out->active = (g2_active && out->standalone_requested && !out->critical_process) ? 1 : 0;
    return out->active;
}

#ifdef __cplusplus
}
#endif

#endif /* NVMTL_G2_STANDALONE_GATE_H */
