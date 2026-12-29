#include "nvmtl_native_telemetry.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void check(int ok, const char *msg)
{
    if (!ok) { fprintf(stderr, "FAIL: %s\n", msg); exit(1); }
}

static uint64_t stage_sum(const nvmtl_strict_telemetry_snapshot *s)
{
    uint64_t n = 0;
    for (unsigned i = 0; i < NVMTL_STRICT_STAGE_COUNT; i++) n += s->stage_refusals[i];
    return n;
}

typedef struct { unsigned id; } worker_arg;
static void *worker(void *ptr)
{
    const worker_arg *a = (const worker_arg *)ptr;
    static const nvmtl_strict_stage stages[] = {
        NVMTL_STRICT_STAGE_DECODE, NVMTL_STRICT_STAGE_GATEWAY,
        NVMTL_STRICT_STAGE_FRONTEND, NVMTL_STRICT_STAGE_COMPILE,
        NVMTL_STRICT_STAGE_COMPUTE_CAPTURE, NVMTL_STRICT_STAGE_RENDER_CAPTURE,
        NVMTL_STRICT_STAGE_MULTIPASS, NVMTL_STRICT_STAGE_CMDSCHED
    };
    char detail[32];
    for (unsigned i = 0; i < 200; i++) {
        (void)snprintf(detail, sizeof detail, "worker_%u_%u", a->id, i);
        nvmtl_strict_telemetry_note_refusal(stages[(a->id + i) % 8],
                                            -((int32_t)(a->id + 1)), a->id,
                                            i, (uint64_t)i * 3u, 7u, detail);
    }
    return NULL;
}

int main(void)
{
    nvmtl_strict_telemetry_snapshot s;
    char buf[4096];
    nvmtl_strict_telemetry_reset();
    nvmtl_strict_telemetry_note_refusal(NVMTL_STRICT_STAGE_DECODE, -7, 12, 28, 1042, 0, "cmp2_bad_pred");
    nvmtl_strict_telemetry_note_refusal(NVMTL_STRICT_STAGE_COMPILE, -8, 2, 3, 4, 1, "compile_late");
    nvmtl_strict_telemetry_note_refusal(NVMTL_STRICT_STAGE_RENDER_CAPTURE, -9, 4, 5, 6, 2, "render_late");
    nvmtl_strict_telemetry_note_refusal(NVMTL_STRICT_STAGE_CMDSCHED, -10, 8, 9, 10, 3, "sched_late");
    nvmtl_strict_telemetry_snapshot_get(&s);
    check(s.first_error.valid == 1 && s.first_error.stage == NVMTL_STRICT_STAGE_DECODE, "first error latch");
    check(s.first_error.error_code == -7 && s.first_error.block_id == 12 && s.first_error.record_code == 28, "first error fields");
    check(s.first_error.bit_offset == 1042 && strcmp(s.first_error.detail_tag, "cmp2_bad_pred") == 0, "first error detail");
    check(s.total_refusals == 4 && stage_sum(&s) == 4, "refusal totals");
    check(s.stage_refusals[NVMTL_STRICT_STAGE_DECODE] == 1 && s.stage_refusals[NVMTL_STRICT_STAGE_COMPILE] == 1 && s.stage_refusals[NVMTL_STRICT_STAGE_RENDER_CAPTURE] == 1 && s.stage_refusals[NVMTL_STRICT_STAGE_CMDSCHED] == 1, "stage counts");

    nvmtl_strict_telemetry_reset();
    nvmtl_strict_telemetry_note_refusal(NVMTL_STRICT_STAGE_NONE, 0, 0, 0, 0, 0, "none");
    nvmtl_strict_telemetry_note_refusal((nvmtl_strict_stage)99, 0, 0, 0, 0, 0, "bad");
    nvmtl_strict_telemetry_snapshot_get(&s);
    check(s.first_error.valid == 0 && s.total_refusals == 2 && s.stage_refusals[0] == 2 && stage_sum(&s) == 2, "invalid stage bucket");

    nvmtl_strict_telemetry_reset();
    pthread_t threads[8]; worker_arg args[8];
    for (unsigned i = 0; i < 8; i++) { args[i].id = i; check(pthread_create(&threads[i], NULL, worker, &args[i]) == 0, "pthread create"); }
    for (unsigned i = 0; i < 8; i++) check(pthread_join(threads[i], NULL) == 0, "pthread join");
    nvmtl_strict_telemetry_snapshot_get(&s);
    check(s.first_error.valid == 1 && s.first_error.error_code < 0, "race latch");
    check(s.total_refusals == 1600 && stage_sum(&s) == 1600 && s.silent_fallback_violations == 0, "race totals");

    check(nvmtl_strict_telemetry_format_kv(&s, "/Users/Shared/secret/MyApp \"evil\"\n", buf, sizeof buf) > 0, "KV format");
    check(strstr(buf, "strict_total_refusals=1600") != NULL, "KV totals");
    nvmtl_strict_telemetry_reset();
    nvmtl_strict_telemetry_note_refusal(NVMTL_STRICT_STAGE_DECODE, -7, 12, 28, 1042, 0, "/private/var/bad/key\t\"");
    nvmtl_strict_telemetry_note_silent_fallback_violation(NVMTL_STRICT_STAGE_DECODE);
    nvmtl_strict_telemetry_snapshot_get(&s);
    check(nvmtl_strict_telemetry_format_json(&s, "/Users/Shared/secret/MyApp \"evil\"\n", buf, sizeof buf) > 0, "JSON format");
    check(strstr(buf, "silent_fallback_violations\":1") != NULL, "JSON violation");
    check(strchr(buf, '/') == NULL && strchr(buf, '\n') == NULL && strchr(buf, '\t') == NULL, "sanitized JSON");
    puts(buf);

    for (size_t cap = 0; cap <= 32; cap = cap < 2 ? cap + 1 : cap + 6) {
        unsigned char area[40]; memset(area, 0xA5, sizeof area);
        size_t n = nvmtl_strict_telemetry_format_json(&s, "tag", (char *)area, cap);
        check(n == 0 || n < cap, "tiny cap length");
        if (cap) check(area[cap - 1] == 0 || n < cap - 1, "tiny cap termination");
        check(area[39] == 0xA5, "tiny cap bounds");
    }
    memset(buf, 'x', sizeof buf);
    check(nvmtl_strict_telemetry_format(NVMTL_TELEMETRY_MODE_OFF, &s, "x", buf, sizeof buf) == 0 && buf[0] == '\0', "OFF mode");
    check(nvmtl_strict_telemetry_format_json(NULL, "x", buf, sizeof buf) == 0, "NULL snapshot");
    check(nvmtl_strict_telemetry_format_json(&s, "x", NULL, sizeof buf) == 0, "NULL buffer");
    nvmtl_strict_telemetry_snapshot_get(NULL);
    nvmtl_strict_telemetry_note_pass(NVMTL_STRICT_STAGE_COMPILE);
    nvmtl_strict_telemetry_reset();
    nvmtl_strict_telemetry_snapshot_get(&s);
    check(s.total_refusals == 0 && s.strict_pass_count == 0 && s.first_error.valid == 0, "reset");
    puts("P3C_STRICT_TELEMETRY_OK");
    return 0;
}
