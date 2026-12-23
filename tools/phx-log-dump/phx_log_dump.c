/*
 * phx_log_dump.c -- read-only dump of the PhxBringup in-kernel 12 KiB static log ring (Item 268).
 *
 *   phx_log_dump [--from-seq N] [--max N] [--json]
 *   phx_log_dump --help
 *
 * Selector 114 (PHXN_SEL_DBG_FAULT) op 1: root-only (kIOClientPrivilegeAdministrator), does NOT require
 * phxdebug=1, read-only, bounded, allocation-free, and never touches GPU hardware. The reply carries at most
 * --max entries (1..64) of 192 B each (phxn_log_entry: seq, level 'E'/'I'/'D', reserved[7], text[176]).
 *
 * macOS IOKit only keeps structureOutput inline when it is <= 4096 B; larger outputs switch to an out-of-line
 * structureOutputDescriptor, which selector 114 op 1 rejects (kIOReturnBadArgument). Each single call therefore
 * requests at most PHX_LOG_DUMP_INLINE_CHUNK = 21 entries (21 * 192 = 4032 B <= 4096 B) and the CLI paginates
 * with from_seq = last returned entry.seq + 1 until --max entries are collected, the ring has no more entries,
 * or the kext returns 0 entries. This works against both the live build-36 kext (single-call cap 64) and future
 * kexts that enforce the 21-entry inline cap themselves.
 *
 * Default output is one line per entry: `[seq] [level] text`. --json emits one JSON object aggregating all
 * chunks (entries[] in sequence order, copied = total collected, header metadata from the first reply).
 *
 * Exit codes: 0 ok, 1 usage, 74 selector/open failure, 77 not root (kIOReturnNotPrivileged).
 */
#include <IOKit/IOKitLib.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define UC_TYPE 0x4E34384Eu
#define SEL_HELLO 0
#define SEL_DBG_FAULT 114             /* PHXN_SEL_DBG_FAULT */

#define OP_LOG_RING 1u
#define LOG_RING_MAGIC 0x50484C31u    /* 'PHL1' */
#define LOG_ENTRY_BYTES 192u
#define LOG_ENTRY_TEXT 176u
#define LOG_MAX_ENTRIES 64u
/* 21 * 192 = 4032 B <= 4096 B: keeps every IOKit structureOutput inline (no structureOutputDescriptor). */
#define PHX_LOG_DUMP_INLINE_CHUNK 21u
_Static_assert(PHX_LOG_DUMP_INLINE_CHUNK * LOG_ENTRY_BYTES <= 4096u,
               "inline chunk must stay within the 4096 B IOKit structureOutput limit");
_Static_assert(PHX_LOG_DUMP_INLINE_CHUNK <= LOG_MAX_ENTRIES, "chunk fits within --max");

#define KIOR_NOT_PRIVILEGED 0xE00002C1u
#define KIOR_BAD_ARGUMENT   0xE00002C2u
#define KIOR_UNSUPPORTED    0xE00002C7u
#define KIOR_NOT_READY      0xE00002D8u
#define EX_STEP_FAILED 74
#define EX_NOT_ROOT 77

struct log_entry {
    uint64_t seq;
    uint8_t level;
    uint8_t reserved[7];
    char text[LOG_ENTRY_TEXT];
};
_Static_assert(sizeof(struct log_entry) == LOG_ENTRY_BYTES, "log ring entry must be 192 bytes");

static io_connect_t conn;

static void usage(FILE *out)
{
    fprintf(out,
            "usage: phx_log_dump [--from-seq N] [--max N] [--json] | --help\n"
            "\n"
            "Read-only dump of the PhxBringup in-kernel 12 KiB log ring (selector 114 op 1).\n"
            "Root-only; does NOT require phxdebug=1. Never writes, never touches the GPU.\n"
            "\n"
            "  --from-seq N   first sequence number to read (0 = oldest retained, the default)\n"
            "  --max N        entries to collect, 1..64 (default 64; read in <=21-entry inline chunks)\n"
            "  --json         print one JSON object instead of `[seq] [level] text` lines\n"
            "  --help         show this help and exit\n"
            "\n"
            "Exit codes: 0 ok, 1 usage, 74 selector/open failure, 77 not root.\n");
}

static int parse_u64(const char *s, uint64_t *out)
{
    if (!s || s[0] < '0' || s[0] > '9') return -1;   /* reject empty, sign, whitespace */
    errno = 0;
    char *end = NULL;
    const unsigned long long v = strtoull(s, &end, 10);
    if (errno || !end || *end) return -1;
    *out = (uint64_t)v;
    return 0;
}

static int open_kext(void)
{
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("PhxBringup"));
    if (!svc) {
        fprintf(stderr, "PhxBringup service not found\n");
        return -1;
    }
    kern_return_t kr = IOServiceOpen(svc, mach_task_self(), UC_TYPE, &conn);
    IOObjectRelease(svc);
    if (kr) {
        fprintf(stderr, "IOServiceOpen: 0x%08x\n", (unsigned)kr);
        return -1;
    }
    uint64_t in[2] = {1, 1u << 8};   /* ABI 1, request the additive MINOR capabilities */
    uint64_t out[4] = {0, 0, 0, 0};
    uint32_t n = 4;
    kr = IOConnectCallScalarMethod(conn, SEL_HELLO, in, 2, out, &n);
    if (kr) {
        fprintf(stderr, "Hello: 0x%08x\n", (unsigned)kr);
        return -1;
    }
    if (out[1] != 36)
        fprintf(stderr, "warning: phx-build=%llu, selector 114 op 1 is a build-36 contract\n",
                (unsigned long long)out[1]);
    return 0;
}

static int explain(kern_return_t kr)
{
    switch ((uint32_t)kr) {
    case KIOR_NOT_PRIVILEGED:
        fprintf(stderr, "not root (kIOReturnNotPrivileged)\n");
        return EX_NOT_ROOT;
    case KIOR_BAD_ARGUMENT:
        fprintf(stderr, "selector 114 op 1: bad shape or arguments (kIOReturnBadArgument)\n");
        break;
    case KIOR_UNSUPPORTED:
        fprintf(stderr, "selector 114 op 1: unsupported by this kext build (kIOReturnUnsupported)\n");
        break;
    case KIOR_NOT_READY:
        fprintf(stderr, "selector 114 op 1: user client not ready (kIOReturnNotReady)\n");
        break;
    default:
        break;
    }
    fprintf(stderr, "selector %d op %u failed: 0x%08x\n", SEL_DBG_FAULT, OP_LOG_RING, (unsigned)kr);
    return EX_STEP_FAILED;
}

static char entry_level(const struct log_entry *e)
{
    return (e->level == 'E' || e->level == 'I' || e->level == 'D') ? (char)e->level : '?';
}

static void print_text_entry(const struct log_entry *e)
{
    printf("[%llu] [%c] ", (unsigned long long)e->seq, entry_level(e));
    for (uint32_t i = 0; i < LOG_ENTRY_TEXT; i++) {
        const unsigned char c = (unsigned char)e->text[i];
        if (!c) break;
        if (c < 0x20u || c >= 0x7fu) putchar(' ');
        else putchar((int)c);
    }
    putchar('\n');
}

static void print_json_string(const char *s)
{
    putchar('"');
    for (uint32_t i = 0; i < LOG_ENTRY_TEXT; i++) {
        const unsigned char c = (unsigned char)s[i];
        if (!c) break;
        if (c == '"' || c == '\\') {
            putchar('\\');
            putchar((int)c);
        } else if (c < 0x20u || c >= 0x7fu) {
            printf("\\u%04x", (unsigned)c);
        } else {
            putchar((int)c);
        }
    }
    putchar('"');
}

int main(int argc, char **argv)
{
    uint64_t from_seq = 0;
    uint64_t max = LOG_MAX_ENTRIES;
    int json = 0;

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--help") || !strcmp(argv[i], "-h")) {
            usage(stdout);
            return 0;
        } else if (!strcmp(argv[i], "--json")) {
            json = 1;
        } else if (!strcmp(argv[i], "--from-seq")) {
            if (++i >= argc || parse_u64(argv[i], &from_seq)) {
                fprintf(stderr, "phx_log_dump: --from-seq needs a non-negative integer\n");
                return 1;
            }
        } else if (!strcmp(argv[i], "--max")) {
            uint64_t v = 0;
            if (++i >= argc || parse_u64(argv[i], &v) || v < 1 || v > LOG_MAX_ENTRIES) {
                fprintf(stderr, "phx_log_dump: --max must be an integer in 1..%u\n", LOG_MAX_ENTRIES);
                return 1;
            }
            max = v;
        } else {
            fprintf(stderr, "phx_log_dump: unknown argument: %s\n", argv[i]);
            usage(stderr);
            return 1;
        }
    }

    if (open_kext()) return EX_STEP_FAILED;

    static struct log_entry entries[LOG_MAX_ENTRIES];
    memset(entries, 0, sizeof(entries));
    uint64_t total = 0;
    uint64_t next_from = from_seq;
    uint64_t last_seq = 0;
    uint64_t first_seq = 0;
    uint32_t count = 0;
    uint32_t capacity = 0;
    int have_header = 0;

    while (total < max) {
        uint64_t chunk = max - total;
        if (chunk > PHX_LOG_DUMP_INLINE_CHUNK) chunk = PHX_LOG_DUMP_INLINE_CHUNK;
        uint64_t in[3] = {OP_LOG_RING, next_from, chunk};
        uint64_t out[6] = {0, 0, 0, 0, 0, 0};
        uint32_t nout = 6;
        size_t bytes = (size_t)chunk * sizeof(struct log_entry);
        const kern_return_t kr = IOConnectCallMethod(conn, SEL_DBG_FAULT, in, 3, NULL, 0, out, &nout,
                                                     entries + (size_t)total, &bytes);
        if (kr) {
            IOServiceClose(conn);
            return explain(kr);
        }
        if (nout != 6) {
            IOServiceClose(conn);
            fprintf(stderr, "selector 114 op 1: unexpected scalar count %u/6\n", (unsigned)nout);
            return EX_STEP_FAILED;
        }
        if ((uint32_t)out[0] != LOG_RING_MAGIC) {
            IOServiceClose(conn);
            fprintf(stderr, "selector 114 op 1: bad magic 0x%08llx (want PHL1/0x%08x)\n",
                    (unsigned long long)out[0], LOG_RING_MAGIC);
            return EX_STEP_FAILED;
        }
        if (bytes > (size_t)chunk * sizeof(struct log_entry)) {
            IOServiceClose(conn);
            fprintf(stderr, "selector 114 op 1: reply too large (%zu bytes, chunk %llu)\n", bytes,
                    (unsigned long long)chunk);
            return EX_STEP_FAILED;
        }
        const uint64_t reply_last = out[1];
        const uint32_t reply_copied = (uint32_t)out[5];
        if (reply_copied > chunk || reply_copied > max - total || reply_copied > LOG_MAX_ENTRIES) {
            IOServiceClose(conn);
            fprintf(stderr, "selector 114 op 1: invalid entry count %u (chunk %llu, remaining %llu)\n",
                    reply_copied, (unsigned long long)chunk, (unsigned long long)(max - total));
            return EX_STEP_FAILED;
        }
        for (uint32_t i = 0; i < reply_copied; i++) {
            const uint64_t seq = entries[total + i].seq;
            if (seq == 0 || (i ? seq <= entries[total + i - 1].seq : (next_from && seq < next_from))) {
                IOServiceClose(conn);
                fprintf(stderr, "selector 114 op 1: non-monotonic entry seq %llu (from_seq %llu)\n",
                        (unsigned long long)seq, (unsigned long long)next_from);
                return EX_STEP_FAILED;
            }
        }
        if (!have_header) {
            last_seq = reply_last;
            first_seq = out[2];
            count = (uint32_t)out[3];
            capacity = (uint32_t)out[4];
            have_header = 1;
        }
        if (reply_copied == 0) break;
        total += reply_copied;
        const uint64_t last_copied_seq = entries[total - 1].seq;
        if (last_copied_seq >= reply_last) break;
        /* The kext scans forward from from_seq (skipping evicted/gap seqs), so resume right after the last
         * returned entry. */
        next_from = last_copied_seq + 1;
    }
    IOServiceClose(conn);

    if (json) {
        printf("{\"magic\":\"PHL1\",\"last_seq\":%llu,\"first_seq\":%llu,\"count\":%u,\"capacity\":%u,"
               "\"copied\":%llu,\"entries\":[",
               (unsigned long long)last_seq, (unsigned long long)first_seq, count, capacity,
               (unsigned long long)total);
        for (uint64_t i = 0; i < total; i++) {
            if (i) putchar(',');
            printf("{\"seq\":%llu,\"level\":\"%c\",\"text\":",
                   (unsigned long long)entries[i].seq, entry_level(&entries[i]));
            print_json_string(entries[i].text);
            putchar('}');
        }
        printf("]}\n");
    } else {
        for (uint64_t i = 0; i < total; i++) print_text_entry(&entries[i]);
    }
    return 0;
}
