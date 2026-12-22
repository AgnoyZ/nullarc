/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * Per-application compile profiles and the cache namespace they select.
 *
 * Why this exists, and why only one option:
 *
 * Every per-process rule in this plugin already keys on the executable name
 * getprogname() returns: the allow-list, the WindowServer exclusions, the
 * Chrome-family ANGLE default and the NVMTL_NVENCVT process list.  There is no
 * other app identity in the driver (no bundle identifier is consulted
 * anywhere), so an app profile is matched on that same executable name.
 *
 * Of the many NVMTL_* switches, an audit found exactly one that changes the
 * text or SPIR-V this driver generates: NVMTL_NO_AIR_UNROLL.  It decides
 * whether the AIR->LLVM-IR reader runs the loop-unroll pipeline and it also
 * marks the translator cache tag.  The other switches change runtime and
 * pipeline state, which Mesa keys itself.  A profile therefore exposes only
 * unroll as a compile-affecting option; compile-affecting options are added
 * here only with that kind of evidence, and every field added to
 * nvmtl_compile_options must also be part of the canonical string in
 * nvmtl_profile_tag() so it can never be omitted from a cache key.
 *
 * Runtime sync options (surface_commit_wait, schedule_after_surface_writes,
 * ws_wait_internal and surface_commit_wait_ms) live in the separate
 * nvmtl_runtime_options struct and are deliberately NOT part of
 * nvmtl_profile_tag(): they never change generated SPIR-V or shader binaries,
 * so a profile that sets only runtime options produces the same empty cache
 * tag and the exact Item #32 cache file names as an unprofiled process.
 *
 * Config format (root-owned, see NVMTL_APP_PROFILES / app-profiles.conf):
 *
 *     # comment
 *     profile <name> [unroll=0|1]
 *                    [surface_commit_wait=0|1|inherit]
 *                    [schedule_after_surface_writes=0|1|inherit]
 *                    [ws_wait_internal=0|1|inherit]
 *                    [surface_commit_wait_ms=1..2000|inherit]
 *                    [native_optin=0|1|inherit]...
 *     app <executable-or-*> <profile-name>
 *     deny <executable-or-*>
 *
 * Rules are tried in file order and the first match wins, exactly like the
 * driver's allow-list; put specific apps before a "*" line.  A process that
 * matches no line (or a deny line) keeps the default compile options and the
 * unchanged Item #32 cache namespace, so unprofiled apps never lose their
 * existing cache.  A matched profile gets an extra cache-name component
 * derived from the profile name and its effective compile options -- unless
 * the profile sets only runtime options, in which case the tag stays empty.
 *
 * Runtime-option precedence: an explicit profile value (0 or 1) wins over the
 * global nvrm610.conf / environment default for that process; inherit (-1)
 * leaves the flag on today's exact environment behavior.  The
 * NVMTL_NO_SURFACE_COMMIT_WAIT kill switch and the WindowServer exclusion are
 * unconditional.  See nvmtl_runtime_flag_resolve().
 *
 * Invariant that keeps the Item #32 contract: for the default profile the
 * tag is empty and every file name is byte-for-byte the one Item #32 writes.
 * Only a matched profile adds a component.
 *
 * Plain C with no Foundation so the same code is compiled into the driver and
 * into the offline regression harness.
 */
#ifndef NVMTL_APP_PROFILE_H
#define NVMTL_APP_PROFILE_H

#include <CommonCrypto/CommonDigest.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* Bump when the meaning of a profile, or the set of compile-affecting
 * options, changes.  The schema is part of every profile tag, so a bump makes
 * every older profile-tagged entry unreachable and lets the stale sweep drop
 * them. */
#define NVMTL_APP_PROFILE_SCHEMA "p1"
#define NVMTL_APP_PROFILE_TAG_PREFIX NVMTL_APP_PROFILE_SCHEMA "-"

#define NVMTL_APP_PROFILE_NAME_MAX     48
#define NVMTL_APP_PROFILE_TAG_MAX      32   /* "p1-" + 16 hex + NUL */
#define NVMTL_APP_PROFILE_MAX_LINE     256
#define NVMTL_APP_PROFILE_MAX_PROFILES 16
#define NVMTL_APP_PROFILE_MAX_RULES    32

#define NVMTL_RUNTIME_INHERIT          (-1)
#define NVMTL_SURFACE_COMMIT_WAIT_MS_DEFAULT 250
#define NVMTL_SURFACE_COMMIT_WAIT_MS_MIN     1
#define NVMTL_SURFACE_COMMIT_WAIT_MS_MAX     2000

/* Only fields with evidence that they change generated shader code belong
 * here.  See the file comment. */
typedef struct nvmtl_compile_options {
    int unroll;                 /* NVMTL_NO_AIR_UNROLL absent => 1 */
} nvmtl_compile_options;

/* Runtime-only sync options.  They never alter generated shader code and are
 * never hashed into nvmtl_profile_tag().  Each tristate is -1 = inherit
 * (today's environment/nvrm610.conf behavior), 0 = off, 1 = on. */
typedef struct nvmtl_runtime_options {
    int surface_commit_wait;          /* NVMTL_SURFACE_COMMIT_WAIT */
    int schedule_after_surface_writes;/* NVMTL_SCHEDULE_AFTER_SURFACE_WRITES */
    int ws_wait_internal;             /* NVMTL_WS_WAIT_INTERNAL */
    int surface_commit_wait_ms;       /* NVMTL_SURFACE_COMMIT_WAIT_MS, or inherit */
} nvmtl_runtime_options;

typedef struct nvmtl_app_profile {
    int matched;                /* a profile line selected this process */
    int denied;                 /* a deny line matched before any app line */
    int runtime_only;           /* matched with only runtime options: empty tag */
    char name[NVMTL_APP_PROFILE_NAME_MAX];
    nvmtl_compile_options options;
    nvmtl_runtime_options runtime;
    /* Wave 14 W14-NM2: per-app native opt-in (0 off, 1 on, -1 inherit). This is
     * a runtime option: it never changes generated shader code or the cache tag. */
    int native_optin;
} nvmtl_app_profile;

static inline void nvmtl_runtime_default(nvmtl_runtime_options *r)
{
    if (!r) return;
    r->surface_commit_wait = NVMTL_RUNTIME_INHERIT;
    r->schedule_after_surface_writes = NVMTL_RUNTIME_INHERIT;
    r->ws_wait_internal = NVMTL_RUNTIME_INHERIT;
    r->surface_commit_wait_ms = NVMTL_RUNTIME_INHERIT;
}

static inline void nvmtl_profile_default(nvmtl_app_profile *p)
{
    if (!p) return;
    memset(p, 0, sizeof *p);
    p->options.unroll = 1;
    nvmtl_runtime_default(&p->runtime);
    p->native_optin = NVMTL_RUNTIME_INHERIT;
}

/* The executable name, not a path.  getprogname() already returns the base
 * name; a caller that has a full path gets the same answer. */
static inline const char *nvmtl_app_identity(const char *progname)
{
    if (!progname) return "";
    const char *slash = strrchr(progname, '/');
    return slash ? slash + 1 : progname;
}

/* Whitespace tokenizer that also accepts a double-quoted token, because an
 * executable name can contain a space ("Google Chrome" is special-cased
 * elsewhere in this plugin).  No escapes: names do not contain quotes. */
static inline int nvmtl_profile_tokenize(char *s, char **tok, int max)
{
    int n = 0;
    for (;;) {
        while (*s == ' ' || *s == '\t' || *s == '\r') s++;
        if (!*s) return n;
        if (n == max) return -1;
        if (*s == '"') {
            tok[n++] = ++s;
            while (*s && *s != '"') s++;
            if (*s != '"') return -1;                  /* unterminated quote */
            *s++ = 0;
            if (*s && *s != ' ' && *s != '\t' && *s != '\r') return -1;
        } else {
            tok[n++] = s;
            while (*s && *s != ' ' && *s != '\t' && *s != '\r') s++;
            if (*s) *s++ = 0;
        }
    }
}

static inline int nvmtl_profile_parse_bool(const char *v, int *out)
{
    if (!v || !out) return -1;
    if (!strcmp(v, "1") || !strcmp(v, "on") || !strcmp(v, "true") || !strcmp(v, "yes")) { *out = 1; return 0; }
    if (!strcmp(v, "0") || !strcmp(v, "off") || !strcmp(v, "false") || !strcmp(v, "no")) { *out = 0; return 0; }
    return -1;
}

static inline int nvmtl_profile_parse_tristate(const char *v, int *out)
{
    if (!v || !out) return -1;
    if (!strcmp(v, "inherit") || !strcmp(v, "unset") || !strcmp(v, "default") || !strcmp(v, "-1")) {
        *out = NVMTL_RUNTIME_INHERIT;
        return 0;
    }
    return nvmtl_profile_parse_bool(v, out);
}

/* Decimal 1..2000 ms.  Out-of-range decimal values are clamped to the safe
 * bound (0 -> 1, >2000 -> 2000); non-numeric, signed or empty values are a
 * malformed file.  "inherit"/"unset"/"default"/"-1" resets to inherit. */
static inline int nvmtl_profile_parse_ms(const char *v, int *out)
{
    if (!v || !out) return -1;
    if (!strcmp(v, "inherit") || !strcmp(v, "unset") || !strcmp(v, "default") || !strcmp(v, "-1")) {
        *out = NVMTL_RUNTIME_INHERIT;
        return 0;
    }
    if (!*v) return -1;
    unsigned long n = 0;
    for (const char *p = v; *p; p++) {
        if (*p < '0' || *p > '9') return -1;
        if (n <= NVMTL_SURFACE_COMMIT_WAIT_MS_MAX)
            n = n * 10 + (unsigned long)(*p - '0');
        if (n > NVMTL_SURFACE_COMMIT_WAIT_MS_MAX) n = NVMTL_SURFACE_COMMIT_WAIT_MS_MAX;
    }
    if (n < NVMTL_SURFACE_COMMIT_WAIT_MS_MIN) n = NVMTL_SURFACE_COMMIT_WAIT_MS_MIN;
    *out = (int)n;
    return 0;
}

/* Parse the profile file text for one process identity.  Returns 0 on a well
 * formed file (whether or not anything matched), -1 on a malformed file.  The
 * caller falls back to the default profile on -1.  No allocation and no I/O:
 * every line and every table has a fixed bound. */
static inline int nvmtl_profile_parse(const char *text, size_t len,
                                      const char *identity, nvmtl_app_profile *out)
{
    struct prof { char name[NVMTL_APP_PROFILE_NAME_MAX]; nvmtl_compile_options o; nvmtl_runtime_options r; int native_optin; int has_compile, has_runtime; };
    struct rule { char app[NVMTL_APP_PROFILE_NAME_MAX]; char prof[NVMTL_APP_PROFILE_NAME_MAX]; int deny; };
    static const struct prof empty_prof;
    static const struct rule empty_rule;
    struct prof profs[NVMTL_APP_PROFILE_MAX_PROFILES];
    struct rule rules[NVMTL_APP_PROFILE_MAX_RULES];
    int nprof = 0, nrules = 0;

    if (!out) return -1;
    nvmtl_profile_default(out);
    if (!text) { return len == 0 ? 0 : -1; }

    for (int i = 0; i < NVMTL_APP_PROFILE_MAX_PROFILES; i++) profs[i] = empty_prof;
    for (int i = 0; i < NVMTL_APP_PROFILE_MAX_RULES; i++) rules[i] = empty_rule;

    size_t pos = 0;
    while (pos < len) {
        const size_t start = pos;
        while (pos < len && text[pos] != '\n') pos++;
        const size_t end = pos;
        if (pos < len) pos++;
        size_t L = end - start;

        /* Bound a line before copying it.  An over-long comment is harmless,
         * so skip it; an over-long directive is a malformed file. */
        char line[NVMTL_APP_PROFILE_MAX_LINE];
        if (L >= sizeof line) {
            size_t k = start;
            while (k < end && (text[k] == ' ' || text[k] == '\t' || text[k] == '\r')) k++;
            if (k < end && text[k] == '#') continue;
            return -1;
        }
        if (L) memcpy(line, text + start, L);
        line[L] = 0;

        /* Comments are skipped BEFORE the tokenizer: a '#' line is free text, so it may carry any number of
         * words (the recommended preset's own "# Runtime-only profiles: ..." comment has 14).  Tokenizing it
         * first made the 8-token bound reject the whole file, silently disabling every profile. */
        char *first = line;
        while (*first == ' ' || *first == '\t' || *first == '\r') first++;
        if (*first == '\0' || *first == '#') continue;

        char *tok[8];
        const int nt = nvmtl_profile_tokenize(line, tok, (int)(sizeof tok / sizeof tok[0]));
        if (nt < 0) return -1;
        if (!nt) continue;

        if (!strcmp(tok[0], "profile")) {
            if (nt < 2 || !tok[1][0] || strlen(tok[1]) >= NVMTL_APP_PROFILE_NAME_MAX ||
                nprof >= NVMTL_APP_PROFILE_MAX_PROFILES) return -1;
            for (int i = 0; i < nprof; i++) if (!strcmp(profs[i].name, tok[1])) return -1;
            profs[nprof].name[0] = 0;
            strncat(profs[nprof].name, tok[1], sizeof profs[nprof].name - 1);
            profs[nprof].o.unroll = 1;
            nvmtl_runtime_default(&profs[nprof].r);
            profs[nprof].native_optin = NVMTL_RUNTIME_INHERIT;
            profs[nprof].has_compile = 0;
            profs[nprof].has_runtime = 0;
            for (int i = 2; i < nt; i++) {
                char *eq = strchr(tok[i], '=');
                if (!eq) return -1;                     /* unknown bare option */
                *eq = 0;
                if (!strcmp(tok[i], "unroll")) {
                    if (nvmtl_profile_parse_bool(eq + 1, &profs[nprof].o.unroll) != 0) return -1;
                    profs[nprof].has_compile = 1;
                } else if (!strcmp(tok[i], "surface_commit_wait")) {
                    if (nvmtl_profile_parse_tristate(eq + 1, &profs[nprof].r.surface_commit_wait) != 0) return -1;
                    profs[nprof].has_runtime = 1;
                } else if (!strcmp(tok[i], "schedule_after_surface_writes")) {
                    if (nvmtl_profile_parse_tristate(eq + 1, &profs[nprof].r.schedule_after_surface_writes) != 0) return -1;
                    profs[nprof].has_runtime = 1;
                } else if (!strcmp(tok[i], "ws_wait_internal")) {
                    if (nvmtl_profile_parse_tristate(eq + 1, &profs[nprof].r.ws_wait_internal) != 0) return -1;
                    profs[nprof].has_runtime = 1;
                } else if (!strcmp(tok[i], "surface_commit_wait_ms")) {
                    if (nvmtl_profile_parse_ms(eq + 1, &profs[nprof].r.surface_commit_wait_ms) != 0) return -1;
                    profs[nprof].has_runtime = 1;
                } else if (!strcmp(tok[i], "native_optin")) {
                    if (nvmtl_profile_parse_tristate(eq + 1, &profs[nprof].native_optin) != 0) return -1;
                    /* Runtime-only: never changes the shader cache namespace/tag. */
                    profs[nprof].has_runtime = 1;
                } else {
                    return -1;                          /* unknown option: refuse, never ignore */
                }
            }
            nprof++;
        } else if (!strcmp(tok[0], "app")) {
            if (nt != 3 || !tok[1][0] || !tok[2][0] ||
                strlen(tok[1]) >= NVMTL_APP_PROFILE_NAME_MAX ||
                strlen(tok[2]) >= NVMTL_APP_PROFILE_NAME_MAX || nrules >= NVMTL_APP_PROFILE_MAX_RULES) return -1;
            rules[nrules].app[0] = 0; strncat(rules[nrules].app, tok[1], sizeof rules[nrules].app - 1);
            rules[nrules].prof[0] = 0; strncat(rules[nrules].prof, tok[2], sizeof rules[nrules].prof - 1);
            rules[nrules].deny = 0;
            nrules++;
        } else if (!strcmp(tok[0], "deny")) {
            if (nt != 2 || !tok[1][0] || strlen(tok[1]) >= NVMTL_APP_PROFILE_NAME_MAX ||
                nrules >= NVMTL_APP_PROFILE_MAX_RULES) return -1;
            rules[nrules].app[0] = 0; strncat(rules[nrules].app, tok[1], sizeof rules[nrules].app - 1);
            rules[nrules].prof[0] = 0;
            rules[nrules].deny = 1;
            nrules++;
        } else {
            return -1;                                  /* unknown directive */
        }
    }

    /* Every app rule must name a profile that exists, even when that rule does
     * not apply to this process: a typo must be reported, not silently kept
     * for some other app to trip over. */
    for (int r = 0; r < nrules; r++) {
        if (rules[r].deny) continue;
        int found = 0;
        for (int p = 0; p < nprof; p++) if (!strcmp(profs[p].name, rules[r].prof)) { found = 1; break; }
        if (!found) return -1;
    }

    const char *me = identity ? identity : "";
    for (int r = 0; r < nrules; r++) {
        if (strcmp(rules[r].app, "*") && strcmp(rules[r].app, me)) continue;
        if (rules[r].deny) { out->denied = 1; return 0; }
        for (int p = 0; p < nprof; p++) {
            if (strcmp(profs[p].name, rules[r].prof)) continue;
            out->matched = 1;
            out->options = profs[p].o;
            out->runtime = profs[p].r;
            out->native_optin = profs[p].native_optin;
            out->runtime_only = (!profs[p].has_compile && profs[p].has_runtime) ? 1 : 0;
            strncat(out->name, profs[p].name, sizeof out->name - 1);
            return 0;
        }
        return -1;                                      /* unreachable after validation */
    }
    return 0;
}

/* The cache component for a matched profile, or "" for the default profile.
 * The profile name and EVERY compile-affecting option are hashed together
 * with the schema, so two profiles that compile differently can never share a
 * cache entry, and changing a profile's options makes its old entries
 * unreachable.  A profile that sets ONLY runtime sync options has
 * runtime_only set and keeps the empty tag (identical to the default
 * profile), so runtime configuration never causes shader cache churn. */
static inline void nvmtl_profile_tag(const nvmtl_app_profile *p, char *out, size_t cap)
{
    if (!out || !cap) return;
    out[0] = 0;
    if (!p || !p->matched || p->runtime_only) return;
    char canon[192];
    int n = snprintf(canon, sizeof canon, "%s|%s|unroll=%d",
                     NVMTL_APP_PROFILE_SCHEMA, p->name, p->options.unroll ? 1 : 0);
    if (n < 0) return;
    uint8_t digest[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256(canon, (CC_LONG)strlen(canon), digest);
    char hex[2 * CC_SHA256_DIGEST_LENGTH + 1];
    for (size_t i = 0; i < sizeof digest; i++) snprintf(hex + 2 * i, 3, "%02x", digest[i]);
    snprintf(out, cap, "%s-%.16s", NVMTL_APP_PROFILE_SCHEMA, hex);
}

/* File-name builders.  With an empty tag they reproduce the Item #32 names
 * exactly; with a tag they add one component before the extension. */
static inline int nvmtl_profile_spv_leaf(char *out, size_t cap, const char *hex,
                                         const char *stage, const char *xlate,
                                         const char *tag)
{
    if (!out || !cap || !hex || !stage || !xlate) return -1;
    const int n = (tag && *tag)
        ? snprintf(out, cap, "%s.%s.%s.%s.c3.spv", hex, stage, xlate, tag)
        : snprintf(out, cap, "%s.%s.%s.c3.spv", hex, stage, xlate);
    return (n > 0 && (size_t)n < cap) ? 0 : -1;
}

static inline int nvmtl_profile_air_leaf(char *out, size_t cap, const char *hex,
                                         int unroll, const char *contract,
                                         const char *tag)
{
    if (!out || !cap || !hex || !contract) return -1;
    const int n = (tag && *tag)
        ? snprintf(out, cap, "%s.%s.%s.%s.cll", hex, unroll ? "u2" : "u0", contract, tag)
        : snprintf(out, cap, "%s.%s.%s.cll", hex, unroll ? "u2" : "u0", contract);
    return (n > 0 && (size_t)n < cap) ? 0 : -1;
}

/* Decide whether a SPIR-V cache file belongs to this translator and a profile
 * schema that is still current.
 *
 * Keep:  <hex>.<stage>.<xlate>.c3.spv              (default profile)
 *        <hex>.<stage>.<xlate>.<p1-tag>.c3.spv     (current profile schema)
 * Drop:  a different translator tag (an older driver built it)
 *        a profile component from an older schema (unreachable after a bump)
 * Keep everything that is not a .c3.spv entry: the index, AIR text and memo
 * files have their own lifetimes.
 *
 * Other current-schema profiles are kept: they may belong to an app running
 * right now, and deleting them would only make that app recompile. */
static inline int nvmtl_profile_spv_keep(const char *name, const char *xlate)
{
    if (!name || !xlate || !*xlate) return 1;
    static const char suffix[] = ".c3.spv";
    const size_t n = strlen(name), sn = sizeof suffix - 1;
    if (n < sn || strcmp(name + n - sn, suffix) != 0) return 1;
    char base[512];
    const size_t bn = n - sn;
    if (bn >= sizeof base) return 0;
    memcpy(base, name, bn);
    base[bn] = 0;

    const char *dots[3];
    int nd = 0;
    char *p = base + strlen(base);
    while (nd < 3) {
        char *d = NULL;
        for (char *q = p; q > base; q--) if (q[-1] == '.') { d = q - 1; break; }
        if (!d) break;
        *d = 0;                 /* terminate the token to its right */
        dots[nd++] = d + 1;
        p = d;
    }

    const char *tok_xlate = NULL, *tok_profile = NULL;
    if (nd == 3) { tok_profile = dots[0]; tok_xlate = dots[1]; }
    else if (nd == 2) { tok_xlate = dots[0]; }
    else return 0;

    /* Match the current translator tag, or its sibling bindless/non-bindless variant
     * (`<tag>` <-> `<tag>-nb`) from the same translator build so RADV default processes and
     * NVMTL_COMPUTE_BACKEND=native processes sharing spvcache never evict each other's live entries. */
    int xlate_ok = (strcmp(tok_xlate, xlate) == 0);
    if (!xlate_ok) {
        const size_t tl = strlen(tok_xlate), xl = strlen(xlate);
        if (tl == xl + 3 && strncmp(tok_xlate, xlate, xl) == 0 && strcmp(tok_xlate + xl, "-nb") == 0)
            xlate_ok = 1;
        else if (xl == tl + 3 && strncmp(xlate, tok_xlate, tl) == 0 && strcmp(xlate + tl, "-nb") == 0)
            xlate_ok = 1;
    }
    if (!xlate_ok) return 0;
    if (tok_profile && strncmp(tok_profile, NVMTL_APP_PROFILE_TAG_PREFIX,
                               sizeof NVMTL_APP_PROFILE_TAG_PREFIX - 1) != 0) return 0;
    return 1;
}

/* Runtime sync option precedence, evaluated once per process by the driver.
 * An explicit profile value (0 or 1) overrides the global nvrm610.conf /
 * environment default for that process.  inherit (-1) leaves the legacy
 * environment behavior untouched.  For surface_commit_wait the kill switch
 * (NVMTL_NO_SURFACE_COMMIT_WAIT) and the WindowServer exclusion remain
 * unconditional regardless of the profile. */
static inline int nvmtl_runtime_flag_resolve(int profile_value, int legacy_value)
{
    if (profile_value == 0 || profile_value == 1) return profile_value;
    return legacy_value ? 1 : 0;
}

/* Wave 8B RC1 (Item 221): decide whether a sealed part must defer publishing Scheduled until GPU
 * completion (_scheduleAfterPublish). Deferring is required when another process may read the IOSurface
 * before the GPU has finished writing it (camera/FaceTime/VideoToolbox/screen capture/UURemote strict_sync,
 * and the legacy path when kernel completion marks are unavailable). For WindowServer, `nvmtl_ws_kernel_waits()`
 * means the display swap already waits on the kernel pending/ready marks (nvmtl_ws_mark_pending /
 * nvmtl_ws_part_landed / nvmtl_ws_mark_ready + NVAccelSurfaceWait + exact receipt publication), so deferring here
 * only re-introduces a full CPU->GPU serialization on the compositor main thread: commitAndWaitUntilSubmitted ->
 * waitUntilScheduled blocks until nvmtlFinishExecution runs after the worker's fence wait. When the kernel marks
 * are active and NVMTL_WS_WAIT_COMPLETION is unset, WindowServer must publish Scheduled at submit.
 *
 *   profile_value  app-profiles.conf schedule_after_surface_writes: -1 inherit, 0 off, 1 on
 *   env_on         NVMTL_SCHEDULE_AFTER_SURFACE_WRITES==1 (the legacy nvrm610.conf default)
 *   is_window_server  getprogname()=="WindowServer"
 *   kernel_waits   nvmtl_ws_kernel_waits() (kernel mark probe; caller must re-evaluate, never bake into a static)
 *   wait_completion NVMTL_WS_WAIT_COMPLETION set (forces the legacy completion wait / deferral)
 *   force_after    NVMTL_WS_FORCE_SCHEDULE_AFTER_WRITES==1 diagnostic override: restore legacy deferral
 *
 * Returns 1 to set _scheduleAfterPublish (defer Scheduled), 0 to publish Scheduled at submit. */
static inline int nvmtl_ws_schedule_after_writes_resolve(int profile_value, int env_on,
                                                         int is_window_server, int kernel_waits,
                                                         int wait_completion, int force_after)
{
    const int legacy = nvmtl_runtime_flag_resolve(profile_value, env_on);
    if (force_after) return 1;                                  /* diagnostic: restore the deferral */
    if (is_window_server && kernel_waits && !wait_completion) return 0;   /* kernel marks order the swap */
    return legacy;
}

static inline int nvmtl_surface_commit_wait_effective(int profile_value, int legacy_on,
                                                      int kill_switch, int is_window_server)
{
    const int on = nvmtl_runtime_flag_resolve(profile_value, legacy_on);
    return on && !kill_switch && !is_window_server;
}

static inline int nvmtl_runtime_wait_ms_resolve(int profile_ms, int env_valid, unsigned env_ms)
{
    if (profile_ms >= NVMTL_SURFACE_COMMIT_WAIT_MS_MIN &&
        profile_ms <= NVMTL_SURFACE_COMMIT_WAIT_MS_MAX) return profile_ms;
    if (env_valid && env_ms >= NVMTL_SURFACE_COMMIT_WAIT_MS_MIN &&
        env_ms <= NVMTL_SURFACE_COMMIT_WAIT_MS_MAX) return (int)env_ms;
    return NVMTL_SURFACE_COMMIT_WAIT_MS_DEFAULT;
}

/* Driver-side accessor (implemented in NVMTLLibraryLoad.m, same translation
 * unit); returns the cached per-process profile.  It stays static so the
 * plugin's export table is unchanged.  Header-only tests never call it. */
#if defined(__GNUC__) || defined(__clang__)
#define NVMTL_APP_PROFILE_UNUSED __attribute__((unused))
#else
#define NVMTL_APP_PROFILE_UNUSED
#endif
static const nvmtl_app_profile *nvmtl_app_profile_this_process(void) NVMTL_APP_PROFILE_UNUSED;

#endif /* NVMTL_APP_PROFILE_H */
