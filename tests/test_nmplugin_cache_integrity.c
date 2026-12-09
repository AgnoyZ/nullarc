/*
 * Offline regressions for the NVMTL cache record format.
 *
 * These run on the CPU only: truncation, bit-rot, torn records, bounded reads,
 * cross-version entries, and concurrent writers racing a reader on one path.
 * They exercise the exact header the driver compiles in.
 *
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 */
#define _DARWIN_C_SOURCE 1

#include <dirent.h>
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "nvmtl_cache_rec.h"

static int g_failures;

#define CHECK(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        g_failures++; \
    } \
} while (0)

/* A minimal but complete SPIR-V module: 5-word header + one OpNop. */
static size_t make_spirv(uint8_t *buf, size_t cap)
{
    if (cap < 24) return 0;
    memset(buf, 0, 24);
    nvmtl_cache_put32(buf + 0, 0x07230203u);   /* magic      */
    nvmtl_cache_put32(buf + 4, 0x00010500u);   /* version    */
    nvmtl_cache_put32(buf + 8, 0x00070000u);   /* generator  */
    nvmtl_cache_put32(buf + 12, 1u);           /* id bound   */
    nvmtl_cache_put32(buf + 16, 0u);           /* schema     */
    nvmtl_cache_put32(buf + 20, 0x00010000u);  /* OpNop      */
    return 24;
}

static int path_join(char *out, size_t cap, const char *dir, const char *leaf)
{
    int n = snprintf(out, cap, "%s/%s", dir, leaf);
    return n > 0 && (size_t)n < cap;
}

static void test_roundtrip(void)
{
    uint8_t payload[300];
    for (size_t i = 0; i < sizeof payload; i++) payload[i] = (uint8_t)(i * 7u + 3u);

    uint8_t rec[NVMTL_CACHE_HEADER_BYTES + sizeof payload];
    CHECK(nvmtl_cache_encode(rec, sizeof rec, payload, sizeof payload, NVMTL_CACHE_KIND_SPIRV) == 0);
    CHECK(nvmtl_cache_has_magic(rec, sizeof rec));

    const uint8_t *body = NULL;
    size_t n = 0;
    CHECK(nvmtl_cache_decode(rec, sizeof rec, sizeof payload, NVMTL_CACHE_KIND_SPIRV, &body, &n) == NVMTL_CACHE_OK);
    CHECK(n == sizeof payload);
    CHECK(body == rec + NVMTL_CACHE_HEADER_BYTES);
    CHECK(memcmp(body, payload, n) == 0);

    /* kind 0 accepts any kind */
    CHECK(nvmtl_cache_decode(rec, sizeof rec, sizeof payload, 0, &body, &n) == NVMTL_CACHE_OK);
    /* a different expected kind is a miss */
    CHECK(nvmtl_cache_decode(rec, sizeof rec, sizeof payload, NVMTL_CACHE_KIND_FN_CONST, &body, &n) ==
          NVMTL_CACHE_ERR_KIND);

    /* every kind round-trips under its own tag */
    const uint16_t kinds[] = { NVMTL_CACHE_KIND_SPIRV, NVMTL_CACHE_KIND_FN_CONST,
                               NVMTL_CACHE_KIND_AIR_TEXT, NVMTL_CACHE_KIND_INDEX,
                               NVMTL_CACHE_KIND_REFLECT, NVMTL_CACHE_KIND_LINK,
                               NVMTL_CACHE_KIND_VARIANT };
    for (size_t i = 0; i < sizeof kinds / sizeof kinds[0]; i++) {
        CHECK(nvmtl_cache_encode(rec, sizeof rec, payload, sizeof payload, kinds[i]) == 0);
        CHECK(nvmtl_cache_decode(rec, sizeof rec, sizeof payload, kinds[i], &body, &n) == NVMTL_CACHE_OK);
    }

    /* empty payloads are representable */
    uint8_t empty[NVMTL_CACHE_HEADER_BYTES];
    CHECK(nvmtl_cache_encode(empty, sizeof empty, NULL, 0, NVMTL_CACHE_KIND_AIR_TEXT) == 0);
    CHECK(nvmtl_cache_decode(empty, sizeof empty, 0, NVMTL_CACHE_KIND_AIR_TEXT, &body, &n) == NVMTL_CACHE_OK);
    CHECK(n == 0);

    /* impossible sizes and truncated output buffers are rejected */
    CHECK(nvmtl_cache_encoded_size(SIZE_MAX) == 0);
    CHECK(nvmtl_cache_encode(rec, NVMTL_CACHE_HEADER_BYTES - 1, payload, 1, NVMTL_CACHE_KIND_SPIRV) == -1);
    CHECK(nvmtl_cache_encode(NULL, sizeof rec, payload, 1, NVMTL_CACHE_KIND_SPIRV) == -1);
}

static void test_truncation(void)
{
    uint8_t payload[200];
    memset(payload, 0x5a, sizeof payload);
    uint8_t rec[NVMTL_CACHE_HEADER_BYTES + sizeof payload];
    CHECK(nvmtl_cache_encode(rec, sizeof rec, payload, sizeof payload, NVMTL_CACHE_KIND_SPIRV) == 0);

    const size_t cuts[] = { 0, 1, 3, 4, 8, 16, 32,
                            NVMTL_CACHE_HEADER_BYTES - 1, NVMTL_CACHE_HEADER_BYTES,
                            NVMTL_CACHE_HEADER_BYTES + 1, sizeof rec - 1 };
    for (size_t i = 0; i < sizeof cuts / sizeof cuts[0]; i++) {
        const uint8_t *body = NULL;
        size_t n = 0;
        int rc = nvmtl_cache_decode(rec, cuts[i], sizeof payload, NVMTL_CACHE_KIND_SPIRV, &body, &n);
        CHECK(rc != NVMTL_CACHE_OK);
    }

    /* exactly one byte too many is also rejected */
    uint8_t grown[NVMTL_CACHE_HEADER_BYTES + sizeof payload + 1];
    memcpy(grown, rec, sizeof rec);
    grown[sizeof rec] = 0;
    const uint8_t *body = NULL;
    size_t n = 0;
    CHECK(nvmtl_cache_decode(grown, sizeof grown, sizeof payload, NVMTL_CACHE_KIND_SPIRV, &body, &n) ==
          NVMTL_CACHE_ERR_LENGTH);
}

static void test_corruption(void)
{
    uint8_t payload[128];
    for (size_t i = 0; i < sizeof payload; i++) payload[i] = (uint8_t)(i ^ 0x3c);
    uint8_t rec[NVMTL_CACHE_HEADER_BYTES + sizeof payload];
    const uint8_t *body = NULL;
    size_t n = 0;

    /* one bit in the payload */
    CHECK(nvmtl_cache_encode(rec, sizeof rec, payload, sizeof payload, NVMTL_CACHE_KIND_SPIRV) == 0);
    rec[NVMTL_CACHE_HEADER_BYTES + 51] ^= 0x01;
    CHECK(nvmtl_cache_decode(rec, sizeof rec, sizeof payload, NVMTL_CACHE_KIND_SPIRV, &body, &n) ==
          NVMTL_CACHE_ERR_CHECKSUM);

    /* magic */
    CHECK(nvmtl_cache_encode(rec, sizeof rec, payload, sizeof payload, NVMTL_CACHE_KIND_SPIRV) == 0);
    rec[2] = 'X';
    CHECK(nvmtl_cache_decode(rec, sizeof rec, sizeof payload, NVMTL_CACHE_KIND_SPIRV, &body, &n) ==
          NVMTL_CACHE_ERR_MAGIC);

    /* format version (the cross-version case) */
    CHECK(nvmtl_cache_encode(rec, sizeof rec, payload, sizeof payload, NVMTL_CACHE_KIND_SPIRV) == 0);
    nvmtl_cache_put16(rec + 4, (uint16_t)(NVMTL_CACHE_FORMAT_VERSION + 1u));
    CHECK(nvmtl_cache_decode(rec, sizeof rec, sizeof payload, NVMTL_CACHE_KIND_SPIRV, &body, &n) ==
          NVMTL_CACHE_ERR_VERSION);

    /* payload kind */
    CHECK(nvmtl_cache_encode(rec, sizeof rec, payload, sizeof payload, NVMTL_CACHE_KIND_SPIRV) == 0);
    nvmtl_cache_put16(rec + 6, NVMTL_CACHE_KIND_INDEX);
    CHECK(nvmtl_cache_decode(rec, sizeof rec, sizeof payload, NVMTL_CACHE_KIND_SPIRV, &body, &n) ==
          NVMTL_CACHE_ERR_KIND);

    /* a length field that disagrees with the file size but stays under the bound */
    CHECK(nvmtl_cache_encode(rec, sizeof rec, payload, sizeof payload, NVMTL_CACHE_KIND_SPIRV) == 0);
    nvmtl_cache_put64(rec + 8, (uint64_t)sizeof payload - 1u);
    CHECK(nvmtl_cache_decode(rec, sizeof rec, sizeof payload, NVMTL_CACHE_KIND_SPIRV, &body, &n) ==
          NVMTL_CACHE_ERR_LENGTH);

    /* a length field over the caller's bound is refused before any copy */
    CHECK(nvmtl_cache_encode(rec, sizeof rec, payload, sizeof payload, NVMTL_CACHE_KIND_SPIRV) == 0);
    nvmtl_cache_put64(rec + 8, 1ull << 40);
    CHECK(nvmtl_cache_decode(rec, sizeof rec, sizeof payload, NVMTL_CACHE_KIND_SPIRV, &body, &n) ==
          NVMTL_CACHE_ERR_OVERSIZE);
}

static void test_spirv_validator(void)
{
    uint8_t spv[64];
    size_t n = make_spirv(spv, sizeof spv);
    CHECK(n == 24);
    CHECK(nvmtl_spirv_is_whole(spv, n) == 1);

    /* header-only (a one-instruction module with its tail cut) */
    CHECK(nvmtl_spirv_is_whole(spv, 20) == 0);
    /* partial word / short */
    CHECK(nvmtl_spirv_is_whole(spv, 23) == 0);
    CHECK(nvmtl_spirv_is_whole(spv, 16) == 0);
    /* runs past the end: claim a two-word instruction at the last word */
    nvmtl_cache_put32(spv + 20, 0x00020000u);
    CHECK(nvmtl_spirv_is_whole(spv, 24) == 0);
    /* zero-word instruction appended */
    make_spirv(spv, sizeof spv);
    nvmtl_cache_put32(spv + 24, 0x00000000u);
    CHECK(nvmtl_spirv_is_whole(spv, 28) == 0);
    /* a legitimate extra OpNop is whole */
    nvmtl_cache_put32(spv + 24, 0x00010000u);
    CHECK(nvmtl_spirv_is_whole(spv, 28) == 1);
    /* bad magic */
    make_spirv(spv, sizeof spv);
    nvmtl_cache_put32(spv, 0xdeadbeefu);
    CHECK(nvmtl_spirv_is_whole(spv, 24) == 0);
    /* zero id bound */
    make_spirv(spv, sizeof spv);
    nvmtl_cache_put32(spv + 12, 0u);
    CHECK(nvmtl_spirv_is_whole(spv, 24) == 0);
    /* future major version */
    make_spirv(spv, sizeof spv);
    nvmtl_cache_put32(spv + 4, 0x00030000u);
    CHECK(nvmtl_spirv_is_whole(spv, 24) == 0);
}

static void test_air_validator(void)
{
    const char *ok1 = "; ModuleID = 'air'\ntarget triple = \"air64-apple-macos\"\n";
    const char *ok2 = "define void @main() { ret void }\n";
    CHECK(nvmtl_air_text_is_whole((const uint8_t *)ok1, strlen(ok1)) == 1);
    CHECK(nvmtl_air_text_is_whole((const uint8_t *)ok2, strlen(ok2)) == 1);

    uint8_t junk[64];
    memset(junk, 'A', sizeof junk);
    CHECK(nvmtl_air_text_is_whole(junk, sizeof junk) == 0);   /* no marker */

    memset(junk, 'A', sizeof junk);
    junk[10] = 0;
    CHECK(nvmtl_air_text_is_whole(junk, sizeof junk) == 0);   /* spliced NUL */

    CHECK(nvmtl_air_text_is_whole((const uint8_t *)"short", 5) == 0);
}

static void test_read_bounds(void)
{
    char dir[] = "/tmp/nvmtl-cache-test-XXXXXX";
    CHECK(mkdtemp(dir) != NULL);

    char path[PATH_MAX];
    CHECK(path_join(path, sizeof path, dir, "bounded.bin"));

    uint8_t data[200];
    memset(data, 0x11, sizeof data);
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
    CHECK(fd >= 0);
    CHECK(fd >= 0 && write(fd, data, sizeof data) == (ssize_t)sizeof data);
    if (fd >= 0) close(fd);

    size_t n = 123;
    CHECK(nvmtl_cache_read_file(path, sizeof data - 1, &n) == NULL);
    CHECK(n == 0);
    uint8_t *got = nvmtl_cache_read_file(path, sizeof data, &n);
    CHECK(got != NULL);
    if (got) {
        CHECK(n == sizeof data);
        CHECK(memcmp(got, data, n) == 0);
        free(got);
    }

    /* missing file and a directory are both refused */
    char missing[PATH_MAX];
    CHECK(path_join(missing, sizeof missing, dir, "missing.bin"));
    CHECK(nvmtl_cache_read_file(missing, 64, &n) == NULL);
    CHECK(nvmtl_cache_read_file(dir, 64, &n) == NULL);

    unlink(path);
    rmdir(dir);
}

static int count_temp_files(const char *dir)
{
    DIR *dh = opendir(dir);
    if (!dh) return -1;
    int count = 0;
    struct dirent *de;
    while ((de = readdir(dh)) != NULL) {
        if (de->d_name[0] == '.') continue;
        if (strstr(de->d_name, ".tmp-") != NULL) count++;
    }
    closedir(dh);
    return count;
}

static void test_atomic_write(void)
{
    char dir[] = "/tmp/nvmtl-cache-test-XXXXXX";
    CHECK(mkdtemp(dir) != NULL);
    char path[PATH_MAX];
    CHECK(path_join(path, sizeof path, dir, "record.bin"));

    uint8_t payload[4096];
    memset(payload, 'A', sizeof payload);
    uint8_t rec[NVMTL_CACHE_HEADER_BYTES + sizeof payload];
    CHECK(nvmtl_cache_encode(rec, sizeof rec, payload, sizeof payload, NVMTL_CACHE_KIND_SPIRV) == 0);

    const char *step = NULL;
    CHECK(nvmtl_cache_write_atomic(path, rec, sizeof rec, &step) == 0);

    size_t n = 0;
    uint8_t *got = nvmtl_cache_read_file(path, sizeof rec, &n);
    CHECK(got != NULL);
    if (got) {
        const uint8_t *body = NULL;
        size_t bn = 0;
        CHECK(nvmtl_cache_decode(got, n, sizeof payload, NVMTL_CACHE_KIND_SPIRV, &body, &bn) == NVMTL_CACHE_OK);
        CHECK(bn == sizeof payload);
        free(got);
    }
    CHECK(count_temp_files(dir) == 0);

    /* replace it; the final content is the second record and still whole */
    memset(payload, 'B', sizeof payload);
    CHECK(nvmtl_cache_encode(rec, sizeof rec, payload, sizeof payload, NVMTL_CACHE_KIND_SPIRV) == 0);
    CHECK(nvmtl_cache_write_atomic(path, rec, sizeof rec, &step) == 0);
    got = nvmtl_cache_read_file(path, sizeof rec, &n);
    CHECK(got != NULL);
    if (got) {
        CHECK(n > NVMTL_CACHE_HEADER_BYTES && got[NVMTL_CACHE_HEADER_BYTES] == 'B');
        free(got);
    }
    CHECK(count_temp_files(dir) == 0);

    unlink(path);
    rmdir(dir);
}

#define CONCURRENT_WRITERS 6
#define CONCURRENT_LOOPS   200

typedef struct {
    const char *path;
    uint8_t tag;
    int errors;
} writer_arg;

typedef struct {
    const char *path;
    size_t max_record;
    _Atomic int *done;
    int reads;
    int errors;
} reader_arg;

static void *concurrent_writer(void *v)
{
    writer_arg *a = v;
    uint8_t payload[16384];
    memset(payload, a->tag, sizeof payload);
    const size_t need = nvmtl_cache_encoded_size(sizeof payload);
    for (int i = 0; i < CONCURRENT_LOOPS; i++) {
        uint8_t *rec = malloc(need);
        if (!rec || nvmtl_cache_encode(rec, need, payload, sizeof payload, NVMTL_CACHE_KIND_SPIRV) != 0) {
            free(rec);
            a->errors++;
            break;
        }
        const char *step = NULL;
        if (nvmtl_cache_write_atomic(a->path, rec, need, &step) != 0) a->errors++;
        free(rec);
    }
    return NULL;
}

static void *concurrent_reader(void *v)
{
    reader_arg *a = v;
    for (;;) {
        size_t n = 0;
        uint8_t *buf = nvmtl_cache_read_file(a->path, a->max_record, &n);
        if (buf) {
            const uint8_t *body = NULL;
            size_t bn = 0;
            if (nvmtl_cache_decode(buf, n, sizeof(uint8_t) * 16384, NVMTL_CACHE_KIND_SPIRV, &body, &bn) !=
                NVMTL_CACHE_OK) {
                a->errors++;
            } else {
                CHECK(bn == 16384);
                const uint8_t tag = body[0];
                CHECK(tag >= 1 && tag <= CONCURRENT_WRITERS);
                for (size_t i = 1; i < bn; i++) {
                    if (body[i] != tag) { a->errors++; break; }
                }
                a->reads++;
            }
            free(buf);
        }
        if (atomic_load_explicit(a->done, memory_order_acquire) == CONCURRENT_WRITERS) break;
    }
    return NULL;
}

static void test_concurrent_writers(void)
{
    char dir[] = "/tmp/nvmtl-cache-test-XXXXXX";
    CHECK(mkdtemp(dir) != NULL);
    char path[PATH_MAX];
    CHECK(path_join(path, sizeof path, dir, "shared.bin"));

    pthread_t writers[CONCURRENT_WRITERS];
    writer_arg wargs[CONCURRENT_WRITERS];
    for (int i = 0; i < CONCURRENT_WRITERS; i++) {
        wargs[i].path = path;
        wargs[i].tag = (uint8_t)(i + 1);
        wargs[i].errors = 0;
    }

    _Atomic int done = 0;
    reader_arg rarg = { path, nvmtl_cache_encoded_size(16384), &done, 0, 0 };

    for (int i = 0; i < CONCURRENT_WRITERS; i++)
        CHECK(pthread_create(&writers[i], NULL, concurrent_writer, &wargs[i]) == 0);

    pthread_t reader;
    CHECK(pthread_create(&reader, NULL, concurrent_reader, &rarg) == 0);

    for (int i = 0; i < CONCURRENT_WRITERS; i++) {
        pthread_join(writers[i], NULL);
        CHECK(wargs[i].errors == 0);
        atomic_fetch_add_explicit(&done, 1, memory_order_release);
    }
    pthread_join(reader, NULL);

    CHECK(rarg.errors == 0);
    CHECK(rarg.reads > 0);          /* the reader really did observe writers */

    /* One last complete record exists and no temp files are left behind. */
    size_t n = 0;
    uint8_t *buf = nvmtl_cache_read_file(path, rarg.max_record, &n);
    CHECK(buf != NULL);
    if (buf) {
        const uint8_t *body = NULL;
        size_t bn = 0;
        CHECK(nvmtl_cache_decode(buf, n, (size_t)16384, NVMTL_CACHE_KIND_SPIRV, &body, &bn) == NVMTL_CACHE_OK);
        free(buf);
    }
    CHECK(count_temp_files(dir) == 0);

    unlink(path);
    rmdir(dir);
}

static void test_cross_version_entries(void)
{
    /* A v1 record read by a driver that has moved to format v2 is a miss, not a
     * mis-parse.  The current writer emits v1. */
    uint8_t payload[32];
    memset(payload, 0x9, sizeof payload);
    uint8_t rec[NVMTL_CACHE_HEADER_BYTES + sizeof payload];
    CHECK(nvmtl_cache_encode(rec, sizeof rec, payload, sizeof payload, NVMTL_CACHE_KIND_SPIRV) == 0);
    CHECK(nvmtl_cache_get16(rec + 4) == NVMTL_CACHE_FORMAT_VERSION);

    uint8_t old[NVMTL_CACHE_HEADER_BYTES + sizeof payload];
    memcpy(old, rec, sizeof rec);
    nvmtl_cache_put16(old + 4, 0);                 /* an entry from "version 0" */
    const uint8_t *body = NULL;
    size_t n = 0;
    CHECK(nvmtl_cache_decode(old, sizeof old, sizeof payload, NVMTL_CACHE_KIND_SPIRV, &body, &n) ==
          NVMTL_CACHE_ERR_VERSION);

    /* The legacy unwrapped path stays readable (compat), but only when whole. */
    uint8_t spv[64];
    size_t spv_n = make_spirv(spv, sizeof spv);
    CHECK(nvmtl_spirv_is_whole(spv, spv_n) == 1);
    CHECK(nvmtl_spirv_is_whole(spv, spv_n - 4) == 0);
}

int main(void)
{
    test_roundtrip();
    test_truncation();
    test_corruption();
    test_spirv_validator();
    test_air_validator();
    test_read_bounds();
    test_atomic_write();
    test_concurrent_writers();
    test_cross_version_entries();

    if (g_failures) {
        fprintf(stderr, "%d cache integrity check(s) failed\n", g_failures);
        return 1;
    }
    printf("cache integrity: all checks passed\n");
    return 0;
}
