/*
 * Offline regressions for NVMTL per-app compile profiles.
 *
 * These run on the CPU only and exercise the exact parser, tag and cache-name
 * builders the driver compiles in:
 *
 *   - app identity and profile matching (target vs control process scoping);
 *   - compile-affecting option coverage in cache names;
 *   - invalidation of caches written under an older profile or schema;
 *   - bounded, strict parsing (no silent fallback for a malformed file).
 *
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 */
#define _DARWIN_C_SOURCE 1

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nvmtl_app_profile.h"

static int g_failures;

#define CHECK(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        g_failures++; \
    } \
} while (0)

static void test_identity(void)
{
    CHECK(!strcmp(nvmtl_app_identity("Safari"), "Safari"));
    CHECK(!strcmp(nvmtl_app_identity("/Applications/Safari.app/Contents/MacOS/Safari"), "Safari"));
    CHECK(!strcmp(nvmtl_app_identity(""), ""));
    CHECK(!strcmp(nvmtl_app_identity(NULL), ""));
    CHECK(!strcmp(nvmtl_app_identity("WindowServer"), "WindowServer"));
}

static void test_target_vs_control(void)
{
    static const char cfg[] =
        "# app profiles\n"
        "\n"
        "profile tuned unroll=0\n"
        "app TargetApp tuned\n";

    nvmtl_app_profile target, control;
    CHECK(nvmtl_profile_parse(cfg, strlen(cfg), "TargetApp", &target) == 0);
    CHECK(target.matched == 1);
    CHECK(!strcmp(target.name, "tuned"));
    CHECK(target.options.unroll == 0);

    char target_tag[NVMTL_APP_PROFILE_TAG_MAX];
    nvmtl_profile_tag(&target, target_tag, sizeof target_tag);
    CHECK(target_tag[0] != 0);
    CHECK(!strncmp(target_tag, NVMTL_APP_PROFILE_TAG_PREFIX, sizeof NVMTL_APP_PROFILE_TAG_PREFIX - 1));

    /* The control process runs the same driver but is not named by the
     * config: it must keep the default options and the unchanged Item #32
     * cache namespace. */
    CHECK(nvmtl_profile_parse(cfg, strlen(cfg), "ControlApp", &control) == 0);
    CHECK(control.matched == 0);
    CHECK(control.options.unroll == 1);
    char control_tag[NVMTL_APP_PROFILE_TAG_MAX];
    nvmtl_profile_tag(&control, control_tag, sizeof control_tag);
    CHECK(control_tag[0] == 0);

    /* Target and control therefore cannot share an entry. */
    char target_leaf[256], control_leaf[256];
    CHECK(nvmtl_profile_spv_leaf(target_leaf, sizeof target_leaf, "0011", "vertex", "sha256-aa", target_tag) == 0);
    CHECK(nvmtl_profile_spv_leaf(control_leaf, sizeof control_leaf, "0011", "vertex", "sha256-aa", control_tag) == 0);
    CHECK(strcmp(target_leaf, control_leaf) != 0);
}

static void test_quoted_executable_name(void)
{
    /* getprogname() for Chrome is "Google Chrome"; the existing ANGLE rule
     * matches that literal name, so a profile must be able to name it. */
    static const char cfg[] =
        "profile tuned unroll=0\n"
        "app \"Google Chrome\" tuned\n";

    nvmtl_app_profile chrome, notChrome;
    CHECK(nvmtl_profile_parse(cfg, strlen(cfg), "Google Chrome", &chrome) == 0);
    CHECK(chrome.matched == 1);
    CHECK(!strcmp(chrome.name, "tuned"));
    CHECK(chrome.options.unroll == 0);
    CHECK(nvmtl_profile_parse(cfg, strlen(cfg), "Google", &notChrome) == 0);
    CHECK(notChrome.matched == 0);
}

static void test_wildcard_and_deny(void)
{
    static const char cfg[] =
        "deny TargetApp\n"
        "profile fast unroll=1\n"
        "app * fast\n";

    nvmtl_app_profile target, other;
    CHECK(nvmtl_profile_parse(cfg, strlen(cfg), "TargetApp", &target) == 0);
    CHECK(target.matched == 0);
    CHECK(target.denied == 1);
    CHECK(target.options.unroll == 1);

    CHECK(nvmtl_profile_parse(cfg, strlen(cfg), "OtherApp", &other) == 0);
    CHECK(other.matched == 1);
    CHECK(!strcmp(other.name, "fast"));
    CHECK(other.options.unroll == 1);
}

static void test_first_match_wins(void)
{
    /* Specific line before the wildcard, as the allow-list documents. */
    static const char cfg[] =
        "profile tuned unroll=0\n"
        "profile fast unroll=1\n"
        "app TargetApp tuned\n"
        "app * fast\n";

    nvmtl_app_profile p;
    CHECK(nvmtl_profile_parse(cfg, strlen(cfg), "TargetApp", &p) == 0);
    CHECK(p.matched == 1);
    CHECK(!strcmp(p.name, "tuned"));
    CHECK(p.options.unroll == 0);
}

static void test_compile_affecting_option_changes_tag(void)
{
    nvmtl_app_profile a, b, renamed;
    nvmtl_profile_default(&a);
    nvmtl_profile_default(&b);
    nvmtl_profile_default(&renamed);

    a.matched = 1; strcpy(a.name, "tuned"); a.options.unroll = 0;
    b.matched = 1; strcpy(b.name, "tuned"); b.options.unroll = 1;
    renamed.matched = 1; strcpy(renamed.name, "other"); renamed.options.unroll = 0;

    char ta[NVMTL_APP_PROFILE_TAG_MAX], tb[NVMTL_APP_PROFILE_TAG_MAX], tr[NVMTL_APP_PROFILE_TAG_MAX];
    nvmtl_profile_tag(&a, ta, sizeof ta);
    nvmtl_profile_tag(&b, tb, sizeof tb);
    nvmtl_profile_tag(&renamed, tr, sizeof tr);

    /* The unroll switch is in the key: same name, different option => tag differs. */
    CHECK(ta[0] != 0 && tb[0] != 0);
    CHECK(strcmp(ta, tb) != 0);
    /* The profile identity is in the key too, so two profiles never collide. */
    CHECK(strcmp(ta, tr) != 0);

    /* ... and the actual file names differ, so a lookup cannot cross. */
    char la[256], lb[256];
    CHECK(nvmtl_profile_spv_leaf(la, sizeof la, "0011", "fragment", "sha256-aa", ta) == 0);
    CHECK(nvmtl_profile_spv_leaf(lb, sizeof lb, "0011", "fragment", "sha256-aa", tb) == 0);
    CHECK(strcmp(la, lb) != 0);

    char fa[256], fb[256];
    CHECK(nvmtl_profile_air_leaf(fa, sizeof fa, "0011", a.options.unroll, "a1", ta) == 0);
    CHECK(nvmtl_profile_air_leaf(fb, sizeof fb, "0011", b.options.unroll, "a1", tb) == 0);
    CHECK(strcmp(fa, fb) != 0);
}

static void test_default_names_are_item32(void)
{
    char leaf[256];
    /* Empty tag must reproduce the Item #32 SPIR-V and AIR names exactly. */
    CHECK(nvmtl_profile_spv_leaf(leaf, sizeof leaf, "abcdef", "vertex", "sha256-0123", "") == 0);
    CHECK(!strcmp(leaf, "abcdef.vertex.sha256-0123.c3.spv"));
    CHECK(nvmtl_profile_air_leaf(leaf, sizeof leaf, "abcdef", 1, "a1", "") == 0);
    CHECK(!strcmp(leaf, "abcdef.u2.a1.cll"));
    CHECK(nvmtl_profile_air_leaf(leaf, sizeof leaf, "abcdef", 0, "a1", NULL) == 0);
    CHECK(!strcmp(leaf, "abcdef.u0.a1.cll"));
}

static void test_stale_profile_invalidation(void)
{
    const char *xlate = "sha256-aa";
    /* Current translator, default profile: keep. */
    CHECK(nvmtl_profile_spv_keep("0011.vertex.sha256-aa.c3.spv", xlate) == 1);
    /* Current translator and current schema: keep even for another profile. */
    CHECK(nvmtl_profile_spv_keep("0011.vertex.sha256-aa.p1-0123456789abcdef.c3.spv", xlate) == 1);
    /* Profile tag from an older schema: drop. */
    CHECK(nvmtl_profile_spv_keep("0011.vertex.sha256-aa.p0-0123456789abcdef.c3.spv", xlate) == 0);
    /* A different translator build: drop. */
    CHECK(nvmtl_profile_spv_keep("0011.vertex.sha256-bb.c3.spv", xlate) == 0);
    CHECK(nvmtl_profile_spv_keep("0011.vertex.sha256-bb.p1-0123456789abcdef.c3.spv", xlate) == 0);
    /* Not a SPIR-V entry: never the sweep's business. */
    CHECK(nvmtl_profile_spv_keep("idx2-0011.plist", xlate) == 1);
    CHECK(nvmtl_profile_spv_keep("0011.u0.a1.cll", xlate) == 1);
    CHECK(nvmtl_profile_spv_keep("lk1-001122334455.bin", xlate) == 1);

    /* Old options under the same profile produce a different name; the new
     * lookup cannot find the old entry, which is the invalidation that
     * matters for correctness. */
    nvmtl_app_profile oldp, newp;
    nvmtl_profile_default(&oldp);
    nvmtl_profile_default(&newp);
    oldp.matched = newp.matched = 1;
    strcpy(oldp.name, "tuned"); oldp.options.unroll = 0;
    strcpy(newp.name, "tuned"); newp.options.unroll = 1;
    char told[NVMTL_APP_PROFILE_TAG_MAX], tnew[NVMTL_APP_PROFILE_TAG_MAX];
    nvmtl_profile_tag(&oldp, told, sizeof told);
    nvmtl_profile_tag(&newp, tnew, sizeof tnew);
    char lold[256], lnew[256];
    CHECK(nvmtl_profile_spv_leaf(lold, sizeof lold, "0011", "kernel", "sha256-aa", told) == 0);
    CHECK(nvmtl_profile_spv_leaf(lnew, sizeof lnew, "0011", "kernel", "sha256-aa", tnew) == 0);
    CHECK(strcmp(lold, lnew) != 0);
}

static void test_malformed_files_are_refused(void)
{
    nvmtl_app_profile p;

    static const char *bad[] = {
        "bogus directive\n",
        "profile x turbo=1\n",
        "profile x unroll=maybe\n",
        "app App missing\n",
        "profile x unroll=1 extra\n",
        "app App\n",
        "app \"Google Chrome tuned\n",
        "app \"Google Chrome\"tuned\n",
        "profile \"\" unroll=0\n",
        "app \"\" x\n",
    };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++)
        CHECK(nvmtl_profile_parse(bad[i], strlen(bad[i]), "App", &p) == -1);

    /* An over-long comment is skipped; an over-long directive is an error. */
    char line[400];
    memset(line, 'x', sizeof line);
    line[sizeof line - 1] = 0;
    CHECK(nvmtl_profile_parse(line, strlen(line), "App", &p) == -1);

    char comment[400];
    comment[0] = '#';
    memset(comment + 1, 'x', sizeof comment - 2);
    comment[sizeof comment - 1] = 0;
    CHECK(nvmtl_profile_parse(comment, strlen(comment), "App", &p) == 0);
    CHECK(p.matched == 0);

    /* Empty input is a well-formed file with no rules. */
    CHECK(nvmtl_profile_parse("", 0, "App", &p) == 0);
    CHECK(p.matched == 0);
    CHECK(p.options.unroll == 1);
}

/* Regression: a '#' comment is skipped BEFORE the 8-token tokenizer runs.  A live deployment of the recommended
 * preset silently disabled every profile because its own first comment is 14 whitespace-separated words and the
 * tokenizer returned -1 for the whole file.  Comments are free text: length, indentation and word count are
 * irrelevant.  Real malformed directives must still fail closed. */
static void test_comment_lines_do_not_reject_file(void)
{
    /* 17 words, well past the tokenizer's 8-token bound. */
    static const char longComment[] =
        "# one two three four five six seven eight nine ten eleven twelve thirteen fourteen fifteen sixteen seventeen\n"
        "profile tuned unroll=0\n"
        "app TargetApp tuned\n";
    nvmtl_app_profile p;
    CHECK(nvmtl_profile_parse(longComment, strlen(longComment), "TargetApp", &p) == 0);
    CHECK(p.matched == 1);
    CHECK(!strcmp(p.name, "tuned"));
    CHECK(p.options.unroll == 0);
    CHECK(nvmtl_profile_parse(longComment, strlen(longComment), "OtherApp", &p) == 0);
    CHECK(p.matched == 0);

    /* An indented comment (spaces and tabs) is still a comment, however many words it has. */
    static const char indentedComment[] =
        "\t  \r# indented comment one two three four five six seven eight nine ten eleven twelve\n"
        "profile tuned unroll=0\n"
        "app TargetApp tuned\n";
    CHECK(nvmtl_profile_parse(indentedComment, strlen(indentedComment), "TargetApp", &p) == 0);
    CHECK(p.matched == 1 && !strcmp(p.name, "tuned"));

    /* The exact recommended preset from docs/NVMTL-APP-PROFILES.md.  It must parse as a whole, and its
     * runtime-only profiles must match while keeping the empty (Item #32) cache tag. */
    static const char preset[] =
        "# Runtime-only profiles: empty cache tag, Item #32 shader cache names unchanged.\n"
        "profile strict_sync surface_commit_wait=1 schedule_after_surface_writes=1\n"
        "profile compositor surface_commit_wait=1 schedule_after_surface_writes=1 ws_wait_internal=1\n"
        "profile relaxed surface_commit_wait=0 schedule_after_surface_writes=0 ws_wait_internal=0\n"
        "\n"
        "# Camera / video-call / decode / capture processes (verify getprogname() names).\n"
        "app FaceTime strict_sync\n"
        "app Zoom strict_sync\n"
        "app zoom.us strict_sync\n"
        "app \"Tencent Meeting\" strict_sync\n"
        "app wemeetapp strict_sync\n"
        "app VTDecoderXPCService strict_sync\n"
        "app Camera strict_sync\n"
        "app \"QuickTime Player\" strict_sync\n"
        "\n"
        "# Compositor keeps its internal-pass ordering; WindowServer is still excluded\n"
        "# from surface_commit_wait by driver policy and only uses the other two flags.\n"
        "app WindowServer compositor\n"
        "\n"
        "# Everything else removes the global stalls.\n"
        "app * relaxed\n";

    nvmtl_app_profile camera, ws, ordinary;
    CHECK(nvmtl_profile_parse(preset, strlen(preset), "Camera", &camera) == 0);
    CHECK(camera.matched == 1);
    CHECK(!strcmp(camera.name, "strict_sync"));
    CHECK(camera.runtime_only == 1);
    CHECK(camera.runtime.surface_commit_wait == 1);
    CHECK(camera.runtime.schedule_after_surface_writes == 1);
    CHECK(camera.runtime.ws_wait_internal == NVMTL_RUNTIME_INHERIT);
    char cameraTag[NVMTL_APP_PROFILE_TAG_MAX];
    nvmtl_profile_tag(&camera, cameraTag, sizeof cameraTag);
    CHECK(cameraTag[0] == 0);

    CHECK(nvmtl_profile_parse(preset, strlen(preset), "WindowServer", &ws) == 0);
    CHECK(ws.matched == 1 && !strcmp(ws.name, "compositor"));
    CHECK(ws.runtime_only == 1);
    CHECK(ws.runtime.ws_wait_internal == 1);
    char wsTag[NVMTL_APP_PROFILE_TAG_MAX];
    nvmtl_profile_tag(&ws, wsTag, sizeof wsTag);
    CHECK(wsTag[0] == 0);

    CHECK(nvmtl_profile_parse(preset, strlen(preset), "Safari", &ordinary) == 0);
    CHECK(ordinary.matched == 1 && !strcmp(ordinary.name, "relaxed"));
    CHECK(ordinary.runtime_only == 1);
    CHECK(ordinary.runtime.surface_commit_wait == 0);
    char ordinaryTag[NVMTL_APP_PROFILE_TAG_MAX];
    nvmtl_profile_tag(&ordinary, ordinaryTag, sizeof ordinaryTag);
    CHECK(ordinaryTag[0] == 0);

    /* Fail-closed is unchanged: a non-comment directive past the 8-token bound, an unknown option and a bad
     * quote are still malformed files (never silently ignored). */
    static const char nineTokens[] =
        "profile x unroll=1 surface_commit_wait=1 schedule_after_surface_writes=1 ws_wait_internal=1 "
        "surface_commit_wait_ms=100 one=1 two=1\n";
    static const char unknownOption[] = "profile x turbo=1\n";
    static const char badQuote[] = "app \"Google Chrome tuned\n";
    CHECK(nvmtl_profile_parse(nineTokens, strlen(nineTokens), "App", &p) == -1);
    CHECK(nvmtl_profile_parse(unknownOption, strlen(unknownOption), "App", &p) == -1);
    CHECK(nvmtl_profile_parse(badQuote, strlen(badQuote), "App", &p) == -1);

    /* A comment alone, with no directives, is still a well-formed empty file. */
    static const char commentsOnly[] =
        "# twelve one two three four five six seven eight nine ten eleven twelve\n"
        "   # indented and also long enough to trip the tokenizer if it ran first\n";
    CHECK(nvmtl_profile_parse(commentsOnly, strlen(commentsOnly), "App", &p) == 0);
    CHECK(p.matched == 0 && p.options.unroll == 1);
}

static void test_bool_spellings(void)
{
    static const char cfg[] =
        "profile off unroll=off\n"
        "profile on unroll=on\n"
        "app A off\n"
        "app B on\n";
    nvmtl_app_profile p;
    CHECK(nvmtl_profile_parse(cfg, strlen(cfg), "A", &p) == 0);
    CHECK(p.matched == 1 && p.options.unroll == 0);
    CHECK(nvmtl_profile_parse(cfg, strlen(cfg), "B", &p) == 0);
    CHECK(p.matched == 1 && p.options.unroll == 1);
}

static void test_runtime_options_parse(void)
{
    static const char cfg[] =
        "profile sync surface_commit_wait=1 schedule_after_surface_writes=on "
        "ws_wait_internal=0 surface_commit_wait_ms=120\n"
        "profile inherit surface_commit_wait=inherit\n"
        "profile clamped surface_commit_wait=0 schedule_after_surface_writes=off "
        "ws_wait_internal=1 surface_commit_wait_ms=999999\n"
        "app SyncApp sync\n"
        "app InheritApp inherit\n"
        "app ClampedApp clamped\n";

    nvmtl_app_profile p;
    CHECK(nvmtl_profile_parse(cfg, strlen(cfg), "SyncApp", &p) == 0);
    CHECK(p.matched == 1);
    CHECK(p.options.unroll == 1);
    CHECK(p.runtime.surface_commit_wait == 1);
    CHECK(p.runtime.schedule_after_surface_writes == 1);
    CHECK(p.runtime.ws_wait_internal == 0);
    CHECK(p.runtime.surface_commit_wait_ms == 120);

    CHECK(nvmtl_profile_parse(cfg, strlen(cfg), "InheritApp", &p) == 0);
    CHECK(p.matched == 1);
    CHECK(p.runtime.surface_commit_wait == NVMTL_RUNTIME_INHERIT);
    CHECK(p.runtime.schedule_after_surface_writes == NVMTL_RUNTIME_INHERIT);
    CHECK(p.runtime.ws_wait_internal == NVMTL_RUNTIME_INHERIT);
    CHECK(p.runtime.surface_commit_wait_ms == NVMTL_RUNTIME_INHERIT);

    CHECK(nvmtl_profile_parse(cfg, strlen(cfg), "ClampedApp", &p) == 0);
    CHECK(p.matched == 1);
    CHECK(p.runtime.surface_commit_wait == 0);
    CHECK(p.runtime.schedule_after_surface_writes == 0);
    CHECK(p.runtime.ws_wait_internal == 1);
    CHECK(p.runtime.surface_commit_wait_ms == NVMTL_SURFACE_COMMIT_WAIT_MS_MAX);

    /* Runtime option malformed values are refused, never silently ignored. */
    static const char *bad[] = {
        "profile x surface_commit_wait=maybe\n",
        "profile x schedule_after_surface_writes=2\n",
        "profile x ws_wait_internal=yes-please\n",
        "profile x surface_commit_wait_ms=abc\n",
        "profile x surface_commit_wait_ms=-5\n",
        "profile x surface_commit_wait_ms=+5\n",
        "profile x surface_commit_wait_ms=\n",
        "profile x runtime_only_option=1\n",
    };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++)
        CHECK(nvmtl_profile_parse(bad[i], strlen(bad[i]), "App", &p) == -1);

    /* Out-of-range decimal budgets clamp to the safe 1..2000 window. */
    static const char low[] = "profile x surface_commit_wait_ms=0\napp A x\n";
    CHECK(nvmtl_profile_parse(low, strlen(low), "A", &p) == 0);
    CHECK(p.runtime.surface_commit_wait_ms == NVMTL_SURFACE_COMMIT_WAIT_MS_MIN);
}

static void test_runtime_only_profile_keeps_cache_tag(void)
{
    static const char cfg[] =
        "profile sync surface_commit_wait=1 schedule_after_surface_writes=1 "
        "ws_wait_internal=1 surface_commit_wait_ms=80\n"
        "app CameraApp sync\n";

    nvmtl_app_profile runtimeOnly, unprofiled;
    CHECK(nvmtl_profile_parse(cfg, strlen(cfg), "CameraApp", &runtimeOnly) == 0);
    CHECK(runtimeOnly.matched == 1 && runtimeOnly.runtime_only == 1);
    CHECK(nvmtl_profile_parse(cfg, strlen(cfg), "OtherApp", &unprofiled) == 0);
    CHECK(unprofiled.matched == 0);

    char tr[NVMTL_APP_PROFILE_TAG_MAX], tu[NVMTL_APP_PROFILE_TAG_MAX];
    nvmtl_profile_tag(&runtimeOnly, tr, sizeof tr);
    nvmtl_profile_tag(&unprofiled, tu, sizeof tu);
    CHECK(tr[0] == 0 && tu[0] == 0);

    /* Runtime-only profile yields the exact default/Item #32 cache file names. */
    char lr[256], lu[256], ar[256], au[256];
    CHECK(nvmtl_profile_spv_leaf(lr, sizeof lr, "0011", "vertex", "sha256-aa", tr) == 0);
    CHECK(nvmtl_profile_spv_leaf(lu, sizeof lu, "0011", "vertex", "sha256-aa", tu) == 0);
    CHECK(strcmp(lr, lu) == 0);
    CHECK(!strcmp(lr, "0011.vertex.sha256-aa.c3.spv"));
    CHECK(nvmtl_profile_air_leaf(ar, sizeof ar, "0011", runtimeOnly.options.unroll, "a1", tr) == 0);
    CHECK(nvmtl_profile_air_leaf(au, sizeof au, "0011", unprofiled.options.unroll, "a1", tu) == 0);
    CHECK(strcmp(ar, au) == 0);

    /* Runtime options also cannot perturb a compile-affecting profile's tag:
     * adding runtime knobs keeps the same cache key as the same compile profile. */
    static const char compileOnly[] =
        "profile tuned unroll=0\n"
        "app A tuned\n";
    static const char compileAndRuntime[] =
        "profile tuned unroll=0 surface_commit_wait=1 ws_wait_internal=1\n"
        "app A tuned\n";
    nvmtl_app_profile a, b;
    CHECK(nvmtl_profile_parse(compileOnly, strlen(compileOnly), "A", &a) == 0);
    CHECK(nvmtl_profile_parse(compileAndRuntime, strlen(compileAndRuntime), "A", &b) == 0);
    CHECK(a.runtime_only == 0 && b.runtime_only == 0);
    char ta[NVMTL_APP_PROFILE_TAG_MAX], tb[NVMTL_APP_PROFILE_TAG_MAX];
    nvmtl_profile_tag(&a, ta, sizeof ta);
    nvmtl_profile_tag(&b, tb, sizeof tb);
    CHECK(ta[0] != 0);
    CHECK(strcmp(ta, tb) == 0);
}

static void test_runtime_precedence_matrix(void)
{
    /* Explicit profile value wins over env/global default in both directions. */
    for (int profile = -1; profile <= 1; profile++) {
        for (int env = 0; env <= 1; env++) {
            const int expected = (profile == -1) ? env : profile;
            CHECK(nvmtl_runtime_flag_resolve(profile, env) == expected);
        }
    }
    CHECK(nvmtl_runtime_flag_resolve(NVMTL_RUNTIME_INHERIT, 0) == 0);
    CHECK(nvmtl_runtime_flag_resolve(NVMTL_RUNTIME_INHERIT, 1) == 1);

    /* Surface-commit wait keeps the absolute kill switch and WindowServer exclusion. */
    for (int profile = -1; profile <= 1; profile++) {
        for (int env = 0; env <= 1; env++) {
            const int legacy = (profile == -1) ? env : profile;
            CHECK(nvmtl_surface_commit_wait_effective(profile, env, 0, 0) == legacy);
            CHECK(nvmtl_surface_commit_wait_effective(profile, env, 1, 0) == 0);
            CHECK(nvmtl_surface_commit_wait_effective(profile, env, 0, 1) == 0);
        }
    }
    CHECK(nvmtl_surface_commit_wait_effective(1, 0, 0, 0) == 1);
    CHECK(nvmtl_surface_commit_wait_effective(0, 1, 0, 0) == 0);

    /* Budget precedence: valid profile > valid env > default 250; invalid env keeps default. */
    CHECK(nvmtl_runtime_wait_ms_resolve(NVMTL_RUNTIME_INHERIT, 0, 0) == 250);
    CHECK(nvmtl_runtime_wait_ms_resolve(NVMTL_RUNTIME_INHERIT, 1, 120) == 120);
    CHECK(nvmtl_runtime_wait_ms_resolve(75, 1, 120) == 75);
    CHECK(nvmtl_runtime_wait_ms_resolve(NVMTL_RUNTIME_INHERIT, 0, 120) == 250);
    CHECK(nvmtl_runtime_wait_ms_resolve(NVMTL_RUNTIME_INHERIT, 1, 0) == 250);
    CHECK(nvmtl_runtime_wait_ms_resolve(NVMTL_RUNTIME_INHERIT, 1, 2001) == 250);

    /* Denied/unmatched processes keep runtime inherit defaults and empty tags. */
    static const char cfg[] =
        "deny DeniedApp\n"
        "profile sync surface_commit_wait=0\n"
        "app SyncApp sync\n";
    nvmtl_app_profile p;
    CHECK(nvmtl_profile_parse(cfg, strlen(cfg), "DeniedApp", &p) == 0);
    CHECK(p.denied == 1 && p.matched == 0);
    CHECK(p.runtime.surface_commit_wait == NVMTL_RUNTIME_INHERIT);
    char tag[NVMTL_APP_PROFILE_TAG_MAX];
    nvmtl_profile_tag(&p, tag, sizeof tag);
    CHECK(tag[0] == 0);
}

int main(void)
{
    test_identity();
    test_target_vs_control();
    test_quoted_executable_name();
    test_wildcard_and_deny();
    test_first_match_wins();
    test_compile_affecting_option_changes_tag();
    test_default_names_are_item32();
    test_stale_profile_invalidation();
    test_malformed_files_are_refused();
    test_comment_lines_do_not_reject_file();
    test_bool_spellings();
    test_runtime_options_parse();
    test_runtime_only_profile_keeps_cache_tag();
    test_runtime_precedence_matrix();

    if (g_failures) {
        fprintf(stderr, "app profile: %d check(s) FAILED\n", g_failures);
        return 1;
    }
    printf("app profile: all checks passed\n");
    return 0;
}
