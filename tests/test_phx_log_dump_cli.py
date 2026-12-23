#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""phx_log_dump against a fake PhxBringup connection: selector 114 op 1 shape (3 scalars in, 6 out, chunk*192 B
structure output), the real macOS 4096 B inline structureOutput limit, multi-chunk pagination to --max 64,
magic validation, text/JSON formatting, and argument validation before any I/O."""
from pathlib import Path
import json
import os
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
TOOL = ROOT / 'tools/phx-log-dump/phx_log_dump.c'

FAKE_IOKIT = r'''
#include <IOKit/IOKitLib.h>
#include <mach/mach.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define INLINE_LIMIT 4096u
#define MAX_INLINE_ENTRIES 21u

struct log_entry {
    uint64_t seq;
    uint8_t level;
    uint8_t reserved[7];
    char text[176];
};

static FILE *log(void) { return fopen(getenv("EVENTS"), "a"); }

static uint64_t env_u64(const char *k, uint64_t d) {
    const char *v = getenv(k);
    return (v && *v) ? strtoull(v, NULL, 0) : d;
}

static int seq_missing(uint64_t seq) {
    const char *m = getenv("FAKE_RING_MISSING");
    if (!m || !*m) return 0;
    char buf[256];
    strncpy(buf, m, sizeof(buf) - 1);
    buf[sizeof(buf) - 1] = 0;
    for (char *tok = strtok(buf, ","); tok; tok = strtok(NULL, ","))
        if (strtoull(tok, NULL, 0) == seq) return 1;
    return 0;
}

io_service_t IOServiceGetMatchingService(mach_port_t port, CFDictionaryRef matching) { return 1; }
CFMutableDictionaryRef IOServiceMatching(const char *name) { return NULL; }
kern_return_t IOServiceOpen(io_service_t service, task_t task, uint32_t type, io_connect_t *c) { *c = 1; return 0; }
kern_return_t IOServiceClose(io_connect_t c) { return 0; }
kern_return_t IOObjectRelease(io_object_t o) { return 0; }

kern_return_t IOConnectCallScalarMethod(mach_port_t c, uint32_t sel, const uint64_t *in, uint32_t nin,
                                        uint64_t *out, uint32_t *nout)
{
    FILE *f = log();
    if (!f) return kIOReturnError;
    fprintf(f, "scalar %u %u", sel, nin);
    for (uint32_t i = 0; i < nin; i++) fprintf(f, " %llu", (unsigned long long)in[i]);
    fputc('\n', f);
    fclose(f);
    if (sel != 0) return kIOReturnBadArgument;
    out[0] = 0x00010000; out[1] = 36; out[2] = 0; out[3] = 0;
    *nout = 4;
    return 0;
}

kern_return_t IOConnectCallMethod(mach_port_t c, uint32_t sel, const uint64_t *in, uint32_t nin,
                                  const void *inStruct, size_t inSize, uint64_t *out, uint32_t *nout,
                                  void *outStruct, size_t *outSize)
{
    (void)c; (void)inStruct; (void)inSize;
    FILE *f = log();
    if (!f) return kIOReturnError;
    fprintf(f, "method %u nin=%u", sel, nin);
    for (uint32_t i = 0; i < nin; i++) fprintf(f, " %llu", (unsigned long long)in[i]);
    fprintf(f, " outbytes=%zu\n", outSize ? *outSize : 0);
    fclose(f);
    if (sel != 114 || nin != 3 || !out || !nout || *nout < 6 || !outStruct || !outSize)
        return kIOReturnBadArgument;
    /* Real macOS IOKit switches structureOutput > 4096 B to an out-of-line structureOutputDescriptor; the
     * selector 114 op 1 kext rejects OOL descriptors, so reject > 4096 B here exactly as the live stack does. */
    if (*outSize > INLINE_LIMIT) return kIOReturnBadArgument;
    const kern_return_t kr = getenv("FAKE_KR") ? (kern_return_t)strtoul(getenv("FAKE_KR"), NULL, 0) : 0;
    if (kr) return kr;
    const uint64_t from = in[1];
    const uint64_t max = in[2];
    /* Future kext cap: one inline call carries at most 21 entries. The CLI must paginate. */
    if (max < 1 || max > MAX_INLINE_ENTRIES) return kIOReturnBadArgument;
    if (*outSize != max * sizeof(struct log_entry)) return kIOReturnBadArgument;
    const uint64_t last = env_u64("FAKE_RING_LAST", 0);
    const uint64_t first = getenv("FAKE_RING_FIRST")
        ? env_u64("FAKE_RING_FIRST", 0)
        : (last == 0 ? 0 : (last > 64 ? last - 63 : 1));
    const uint32_t count = getenv("FAKE_RING_COUNT")
        ? (uint32_t)env_u64("FAKE_RING_COUNT", 0)
        : (last >= first && first ? (uint32_t)(last - first + 1) : 0);
    uint64_t magic = getenv("FAKE_MAGIC") ? strtoull(getenv("FAKE_MAGIC"), NULL, 0) : 0x50484C31ull;
    if (getenv("FAKE_BAD_MAGIC_FROM") && from == env_u64("FAKE_BAD_MAGIC_FROM", 0)) magic = 0x12345678ull;
    uint64_t start = from ? from : first;
    if (start && start < first) start = first;
    if (getenv("FAKE_REPLAY")) start = first;   /* broken kext: ignores from_seq and replays the same entries */
    uint64_t copied = 0;
    struct log_entry *e = (struct log_entry *)outStruct;
    for (uint64_t seq = start; start && seq <= last && copied < max; seq++) {
        if (seq_missing(seq)) continue;
        memset(&e[copied], 0, sizeof(e[copied]));
        e[copied].seq = seq;
        if (seq == 102) {
            e[copied].level = 'E';
            snprintf(e[copied].text, sizeof(e[copied].text), "quote \" and \\ and \t tab");
        } else {
            e[copied].level = (seq & 1) ? 'I' : 'D';
            snprintf(e[copied].text, sizeof(e[copied].text), "entry %llu", (unsigned long long)seq);
        }
        copied++;
    }
    out[0] = magic; out[1] = last; out[2] = first; out[3] = count; out[4] = 64; out[5] = copied;
    *nout = 6;
    return 0;
}
'''


class PhxLogDumpCli(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.base = Path(tempfile.mkdtemp())
        compiler = shutil.which('clang') or shutil.which('cc')
        if not compiler:
            raise RuntimeError('C compiler required for CLI regression tests')
        (cls.base / 'fake.c').write_text(FAKE_IOKIT)
        subprocess.run([compiler, '-std=gnu11', '-O2', '-Wall', '-Wextra', '-Werror', '-c',
                        str(TOOL), '-o', str(cls.base / 'tool.o')],
                       check=True, capture_output=True, text=True)
        subprocess.run([compiler, '-std=gnu11', '-O2', '-w', '-framework', 'IOKit', str(cls.base / 'fake.c'),
                        str(cls.base / 'tool.o'), '-o', str(cls.base / 'phx_log_dump')],
                       check=True, capture_output=True, text=True)
        cls.events = cls.base / 'events'

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.base, ignore_errors=True)

    def run_cli(self, args, **env):
        self.events.write_text('')
        result = subprocess.run([str(self.base / 'phx_log_dump')] + args, capture_output=True, text=True,
                                timeout=30, env=dict(os.environ, EVENTS=str(self.events), **env))
        calls = self.events.read_text().splitlines()
        # The real macOS inline structureOutput ceiling: no single IOKit call may exceed 4096 B.
        for call in calls:
            if call.startswith('method '):
                outbytes = int(call.rsplit('outbytes=', 1)[1])
                self.assertLessEqual(outbytes, 4096, call)
        return result, calls

    def json_doc(self, result):
        self.assertEqual(result.returncode, 0, result.stderr)
        return json.loads(result.stdout)

    def assert_seqs(self, doc, seqs):
        self.assertEqual([e['seq'] for e in doc['entries']], seqs)
        self.assertEqual(doc['copied'], len(seqs))

    def test_help_needs_no_io(self):
        result, calls = self.run_cli(['--help'])
        self.assertEqual(result.returncode, 0)
        self.assertIn('usage: phx_log_dump', result.stdout)
        self.assertIn('--from-seq', result.stdout)
        self.assertIn('does NOT require phxdebug=1', result.stdout)
        self.assertEqual(calls, [])

    def test_argument_validation_before_io(self):
        for args in (['--max', '0'], ['--max', '65'], ['--max', 'abc'], ['--from-seq', '-1'],
                     ['--from-seq'], ['--max'], ['--bogus'], ['extra']):
            result, calls = self.run_cli(args)
            self.assertEqual(result.returncode, 1, args)
            self.assertEqual(calls, [], args)

    def test_text_dump_and_selector_shape(self):
        result, calls = self.run_cli(['--from-seq', '5', '--max', '2'],
                                     FAKE_RING_FIRST='101', FAKE_RING_LAST='102')
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(calls[0], 'scalar 0 2 1 256')
        self.assertEqual(calls[1], 'method 114 nin=3 1 5 2 outbytes=384')
        lines = result.stdout.splitlines()
        self.assertEqual(lines, ['[101] [I] entry 101', '[102] [E] quote " and \\ and   tab'])

    def test_json_dump(self):
        result, calls = self.run_cli(['--json'], FAKE_RING_FIRST='101', FAKE_RING_LAST='102')
        self.assertEqual(result.returncode, 0, result.stderr)
        # Default --max 64 is requested as one <=21-entry inline chunk; 2 entries end the pagination.
        self.assertEqual(calls[1], 'method 114 nin=3 1 0 21 outbytes=4032')
        self.assertEqual(len(calls), 2)
        doc = self.json_doc(result)
        self.assertEqual(doc['magic'], 'PHL1')
        self.assertEqual(doc['last_seq'], 102)
        self.assertEqual(doc['first_seq'], 101)
        self.assertEqual(doc['count'], 2)
        self.assertEqual(doc['capacity'], 64)
        self.assertEqual(doc['copied'], 2)
        self.assertEqual(doc['entries'][0], {'seq': 101, 'level': 'I', 'text': 'entry 101'})
        self.assertEqual(doc['entries'][1], {'seq': 102, 'level': 'E', 'text': 'quote " and \\ and \t tab'})

    def test_non_root_rejected(self):
        result, _ = self.run_cli(['--max', '1'], FAKE_KR='0xE00002C1')
        self.assertEqual(result.returncode, 77)
        self.assertIn('not root', result.stderr)
        self.assertEqual(result.stdout, '')

    def test_bad_magic_rejected(self):
        result, _ = self.run_cli(['--max', '1'], FAKE_MAGIC='0x12345678')
        self.assertEqual(result.returncode, 74)
        self.assertIn('bad magic', result.stderr)
        self.assertEqual(result.stdout, '')

    def test_bad_magic_rejected_on_later_chunk(self):
        result, calls = self.run_cli(['--json'], FAKE_RING_LAST='22', FAKE_BAD_MAGIC_FROM='22')
        self.assertEqual(result.returncode, 74)
        self.assertIn('bad magic', result.stderr)
        self.assertEqual(result.stdout, '')
        self.assertEqual(len(calls), 3)   # scalar + chunk from 0 + chunk from 22

    def test_empty_ring(self):
        result, calls = self.run_cli(['--json'])
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(calls[1], 'method 114 nin=3 1 0 21 outbytes=4032')
        self.assertEqual(len(calls), 2)
        doc = self.json_doc(result)
        self.assertEqual((doc['last_seq'], doc['first_seq'], doc['count'], doc['capacity']), (0, 0, 0, 64))
        self.assertEqual((doc['copied'], doc['entries']), (0, []))
        text, _ = self.run_cli(['--max', '64'])
        self.assertEqual(text.returncode, 0, text.stderr)
        self.assertEqual(text.stdout, '')

    def test_three_entries_default_max(self):
        result, calls = self.run_cli(['--json'], FAKE_RING_LAST='3')
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(calls[1], 'method 114 nin=3 1 0 21 outbytes=4032')
        self.assertEqual(len(calls), 2)
        doc = self.json_doc(result)
        self.assertEqual((doc['last_seq'], doc['first_seq'], doc['count']), (3, 1, 3))
        self.assert_seqs(doc, [1, 2, 3])
        self.assertEqual(doc['entries'][2], {'seq': 3, 'level': 'I', 'text': 'entry 3'})

    def test_twenty_one_entries_default_max(self):
        result, calls = self.run_cli(['--json'], FAKE_RING_LAST='21')
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(calls[1], 'method 114 nin=3 1 0 21 outbytes=4032')
        self.assertEqual(len(calls), 2)
        doc = self.json_doc(result)
        self.assertEqual((doc['last_seq'], doc['first_seq'], doc['count'], doc['copied']), (21, 1, 21, 21))
        self.assert_seqs(doc, list(range(1, 22)))
        text, calls = self.run_cli([], FAKE_RING_LAST='21')
        self.assertEqual(text.returncode, 0, text.stderr)
        self.assertEqual(len(text.stdout.splitlines()), 21)
        self.assertEqual(len(calls), 2)

    def test_twenty_two_entries_chunked(self):
        result, calls = self.run_cli(['--json'], FAKE_RING_LAST='22')
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(calls[1], 'method 114 nin=3 1 0 21 outbytes=4032')
        self.assertEqual(calls[2], 'method 114 nin=3 1 22 21 outbytes=4032')
        self.assertEqual(len(calls), 3)
        doc = self.json_doc(result)
        self.assertEqual((doc['last_seq'], doc['first_seq'], doc['count'], doc['copied']), (22, 1, 22, 22))
        self.assert_seqs(doc, list(range(1, 23)))
        explicit, calls = self.run_cli(['--max', '22', '--json'], FAKE_RING_LAST='22')
        self.assertEqual(explicit.returncode, 0, explicit.stderr)
        self.assertEqual([c for c in calls if c.startswith('method ')],
                         ['method 114 nin=3 1 0 21 outbytes=4032',
                          'method 114 nin=3 1 22 1 outbytes=192'])
        self.assertEqual(self.json_doc(explicit)['copied'], 22)

    def test_sixty_four_entries_chunked(self):
        result, calls = self.run_cli(['--json'], FAKE_RING_LAST='64')
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual([c for c in calls if c.startswith('method ')],
                         ['method 114 nin=3 1 0 21 outbytes=4032',
                          'method 114 nin=3 1 22 21 outbytes=4032',
                          'method 114 nin=3 1 43 21 outbytes=4032',
                          'method 114 nin=3 1 64 1 outbytes=192'])
        doc = self.json_doc(result)
        self.assertEqual((doc['last_seq'], doc['first_seq'], doc['count'], doc['capacity']), (64, 1, 64, 64))
        self.assertEqual(doc['copied'], 64)
        self.assert_seqs(doc, list(range(1, 65)))
        self.assertEqual(doc['entries'][63], {'seq': 64, 'level': 'D', 'text': 'entry 64'})
        text, calls = self.run_cli(['--max', '64'], FAKE_RING_LAST='64')
        self.assertEqual(text.returncode, 0, text.stderr)
        self.assertEqual(len(text.stdout.splitlines()), 64)
        self.assertEqual(len([c for c in calls if c.startswith('method ')]), 4)
        partial, calls = self.run_cli(['--max', '30', '--json'], FAKE_RING_LAST='64')
        self.assertEqual(partial.returncode, 0, partial.stderr)
        self.assertEqual([c for c in calls if c.startswith('method ')],
                         ['method 114 nin=3 1 0 21 outbytes=4032',
                          'method 114 nin=3 1 22 9 outbytes=1728'])
        self.assert_seqs(self.json_doc(partial), list(range(1, 31)))

    def test_from_seq_pagination(self):
        result, calls = self.run_cli(['--from-seq', '50', '--json'], FAKE_RING_LAST='64')
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual([c for c in calls if c.startswith('method ')],
                         ['method 114 nin=3 1 50 21 outbytes=4032'])
        self.assert_seqs(self.json_doc(result), list(range(50, 65)))
        result, calls = self.run_cli(['--from-seq', '30', '--max', '25', '--json'], FAKE_RING_LAST='64')
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual([c for c in calls if c.startswith('method ')],
                         ['method 114 nin=3 1 30 21 outbytes=4032',
                          'method 114 nin=3 1 51 4 outbytes=768'])
        self.assert_seqs(self.json_doc(result), list(range(30, 55)))
        # --from-seq past last_seq yields an empty result, not an error.
        result, calls = self.run_cli(['--from-seq', '65', '--json'], FAKE_RING_LAST='64')
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(len(calls), 2)
        self.assert_seqs(self.json_doc(result), [])

    def test_wraparound_ring(self):
        result, calls = self.run_cli(['--json'], FAKE_RING_FIRST='1000', FAKE_RING_LAST='1063')
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual([c for c in calls if c.startswith('method ')],
                         ['method 114 nin=3 1 0 21 outbytes=4032',
                          'method 114 nin=3 1 1021 21 outbytes=4032',
                          'method 114 nin=3 1 1042 21 outbytes=4032',
                          'method 114 nin=3 1 1063 1 outbytes=192'])
        doc = self.json_doc(result)
        self.assertEqual((doc['last_seq'], doc['first_seq'], doc['count'], doc['capacity']), (1063, 1000, 64, 64))
        self.assert_seqs(doc, list(range(1000, 1064)))

    def test_gap_handling(self):
        # Missing seqs (evicted/unreadable slots) are skipped by the kext; pagination resumes after the last
        # returned seq, never stalling on a gap.
        result, calls = self.run_cli(['--json'], FAKE_RING_LAST='25', FAKE_RING_MISSING='5,22')
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual([c for c in calls if c.startswith('method ')],
                         ['method 114 nin=3 1 0 21 outbytes=4032',
                          'method 114 nin=3 1 24 21 outbytes=4032'])
        doc = self.json_doc(result)
        self.assertEqual(doc['count'], 25)
        self.assert_seqs(doc, [s for s in range(1, 26) if s not in (5, 22)])
        # --from-seq pointing at a missing seq advances to the next readable entry.
        result, calls = self.run_cli(['--from-seq', '5', '--max', '8', '--json'],
                                     FAKE_RING_LAST='25', FAKE_RING_MISSING='5')
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assert_seqs(self.json_doc(result), list(range(6, 14)))

    def test_non_monotonic_reply_rejected(self):
        result, calls = self.run_cli(['--json'], FAKE_RING_LAST='64', FAKE_REPLAY='1')
        self.assertEqual(result.returncode, 74)
        self.assertIn('non-monotonic', result.stderr)
        self.assertEqual(result.stdout, '')
        self.assertEqual(len(calls), 3)   # scalar + first chunk + replayed chunk


if __name__ == '__main__':
    unittest.main()
