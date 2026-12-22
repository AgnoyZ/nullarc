/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_native_optin.h - Wave 14 (W14-NM2 / Item 250) default-OFF per-app
 * native opt-in gate.
 *
 * Two opt-in sources are supported for one exact executable identity
 * (getprogname() / app-profiles.conf `app` rule identity):
 *
 *   1. NVMTL_NATIVE_APP_ALLOWLIST=app1,app2  (comma separated, whitespace
 *      trimmed, exact executable names; wildcards and the legacy blanket
 *      spellings `*`, `all` and `1` are rejected fail-closed)
 *   2. app-profiles.conf profile option `native_optin=1` (or on/true/yes)
 *
 * Everything is strictly default-OFF: with neither source matched the answer
 * is 0 and no environment variable is touched, so the RADV path is unchanged.
 *
 * Hard safety guard: WindowServer and the system critical display/compositor
 * daemons are never auto-enabled by either source. A dedicated debug override
 * NVMTL_NATIVE_OPTIN_ALLOW_CRITICAL=1 (exact "1") is required to bypass that
 * guard for an explicitly named process. NVMTL_NO_NATIVE_OPTIN=1 is an
 * unconditional kill switch.
 *
 * Header-only plain C so the driver and the offline regression harness compile
 * the exact same rules.
 */
#ifndef NVMTL_NATIVE_OPTIN_H
#define NVMTL_NATIVE_OPTIN_H

#include <stddef.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NVMTL_NATIVE_OPTIN_ENV_ALLOWLIST      "NVMTL_NATIVE_APP_ALLOWLIST"
#define NVMTL_NATIVE_OPTIN_ENV_ALLOW_CRITICAL "NVMTL_NATIVE_OPTIN_ALLOW_CRITICAL"
#define NVMTL_NATIVE_OPTIN_ENV_KILL           "NVMTL_NO_NATIVE_OPTIN"

/* Executable names that own the display / compositor and must never be
 * auto-opted into the native stack. Matches the established compute-backend
 * exclusion set. */
static inline int nvmtl_native_optin_critical_process(const char *progname)
{
    if (!progname || !progname[0]) return 1; /* no identity: fail closed */
    if (!strcmp(progname, "WindowServer")) return 1;
    if (!strcmp(progname, "loginwindow")) return 1;
    if (!strcmp(progname, "CoreDisplay")) return 1;
    if (!strcmp(progname, "Dock")) return 1;
    if (!strcmp(progname, "WindowManager")) return 1;
    if (!strcmp(progname, "SystemUIServer")) return 1;
    return 0;
}

/* One allowlist token is valid only when it is a concrete executable name.
 * Blanket/wildcard spellings fail closed for the whole list. */
static inline int nvmtl_native_optin_token_valid(const char *tok, size_t len)
{
    if (!tok || len == 0u || len > 255u) return 0;
    if ((len == 1u && tok[0] == '*') ||
        (len == 3u && !memcmp(tok, "all", 3u)) ||
        (len == 1u && tok[0] == '1') ||
        (len == 1u && tok[0] == '0'))
        return 0;
    for (size_t i = 0u; i < len; i++) {
        const unsigned char c = (unsigned char)tok[i];
        if (c == '*' || c == '/' || c == '\\' || c < 0x20u || c == 0x7fu)
            return 0;
    }
    return 1;
}

/* Returns 1 when `allow` is syntactically safe (including empty/NULL), 0 when
 * it contains a wildcard/blanket token that must fail closed. */
static inline int nvmtl_native_optin_allowlist_valid(const char *allow)
{
    if (!allow || !allow[0]) return 1;
    const char *p = allow;
    while (*p) {
        while (*p == ' ' || *p == '\t' || *p == ',') p++;
        if (!*p) break;
        const char *start = p;
        while (*p && *p != ',') p++;
        const char *end = p;
        while (end > start && (end[-1] == ' ' || end[-1] == '\t')) end--;
        if (!nvmtl_native_optin_token_valid(start, (size_t)(end - start)))
            return 0;
    }
    return 1;
}

/* Exact executable-name match against a comma-separated allowlist. Any invalid
 * token (wildcard/blanket) makes the whole list match nothing. */
static inline int nvmtl_native_optin_allowlist_matches(const char *allow, const char *progname)
{
    if (!allow || !allow[0] || !progname || !progname[0]) return 0;
    if (!nvmtl_native_optin_allowlist_valid(allow)) return 0;
    const size_t plen = strlen(progname);
    const char *p = allow;
    while (*p) {
        while (*p == ' ' || *p == '\t' || *p == ',') p++;
        if (!*p) break;
        const char *start = p;
        while (*p && *p != ',') p++;
        const char *end = p;
        while (end > start && (end[-1] == ' ' || end[-1] == '\t')) end--;
        const size_t len = (size_t)(end - start);
        if (len == plen && !memcmp(start, progname, len)) return 1;
    }
    return 0;
}

/* Full per-app opt-in decision. Pure: no getenv, no I/O.
 *   progname             executable basename
 *   env_allowlist        NVMTL_NATIVE_APP_ALLOWLIST (may be NULL)
 *   profile_native_optin 1 = enabled, 0 = explicitly off, -1 = inherit
 *   allow_critical_env   NVMTL_NATIVE_OPTIN_ALLOW_CRITICAL (exact "1" only)
 *   kill_env             NVMTL_NO_NATIVE_OPTIN (exact "1" only)
 * Returns 1 only when an explicit source names this process and the safety
 * guard permits it. */
static inline int nvmtl_native_optin_resolve_ex(const char *progname,
                                                const char *env_allowlist,
                                                int profile_native_optin,
                                                const char *allow_critical_env,
                                                const char *kill_env,
                                                int *via_allowlist_out,
                                                int *via_profile_out)
{
    if (via_allowlist_out) *via_allowlist_out = 0;
    if (via_profile_out) *via_profile_out = 0;
    if (kill_env && kill_env[0] == '1' && kill_env[1] == '\0') return 0;
    if (!progname || !progname[0]) return 0;
    const int allow_critical = (allow_critical_env && allow_critical_env[0] == '1' &&
                                allow_critical_env[1] == '\0') ? 1 : 0;
    if (nvmtl_native_optin_critical_process(progname) && !allow_critical) return 0;
    const int via_allow = nvmtl_native_optin_allowlist_matches(env_allowlist, progname);
    const int via_profile = (profile_native_optin == 1) ? 1 : 0;
    if (via_allowlist_out) *via_allowlist_out = via_allow;
    if (via_profile_out) *via_profile_out = via_profile;
    return (via_allow || via_profile) ? 1 : 0;
}

static inline int nvmtl_native_optin_resolve(const char *progname,
                                             const char *env_allowlist,
                                             int profile_native_optin,
                                             const char *allow_critical_env,
                                             const char *kill_env)
{
    return nvmtl_native_optin_resolve_ex(progname, env_allowlist, profile_native_optin,
                                         allow_critical_env, kill_env, NULL, NULL);
}

#ifdef __cplusplus
}
#endif

#endif /* NVMTL_NATIVE_OPTIN_H */
