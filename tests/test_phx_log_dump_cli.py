#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""phx_log_dump against a fake PhxBringup connection: selector 114 op 1 shape (3 scalars in, 6 out, max*192 B
structure output), magic validation, text/JSON formatting, and argument validation before any I/O."""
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

struct log_entry {
    uint64_t seq;
    uint8_t level;
    uint8_t reserved[7];
    char text[176];
};

static FILE *log(void) { return fopen(getenv("EVENTS"), "a"); }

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
    if (sel != 114 || nin != 3 || !out || !nout || *nout < 6) return kIOReturnBadArgument;
    const kern_return_t kr = getenv("FAKE_KR") ? (kern_return_t)strtoul(getenv("FAKE_KR"), NULL, 0) : 0;
    if (kr) return kr;
    const uint64_t magic = getenv("FAKE_MAGIC") ? strtoull(getenv("FAKE_MAGIC"), NULL, 0) : 0x50484C31ull;
    const uint64_t from = in[1];
    const uint64_t max = in[2];
    if (!outStruct || !outSize || *outSize != max * sizeof(struct log_entry)) return kIOReturnBadArgument;
    struct log_entry *e = (struct log_entry *)outStruct;
    uint32_t n = 0;
    if (max >= 1 && (from == 0 || from <= 101)) {
        memset(&e[n], 0, sizeof(e[n]));
        e[n].seq = 101; e[n].level = 'I';
        snprintf(e[n].text, sizeof(e[n].text), "hello ring %llu", (unsigned long long)max);
        n++;
    }
    if (max >= 2 && (from == 0 || from <= 102)) {
        memset(&e[n], 0, sizeof(e[n]));
        e[n].seq = 102; e[n].level = 'E';
        snprintf(e[n].text, sizeof(e[n].text), "quote \" and \\ and \t tab");
        n++;
    }
    out[0] = magic; out[1] = 102; out[2] = 101; out[3] = 2; out[4] = 64; out[5] = n;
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
        return result, calls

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
        result, calls = self.run_cli(['--from-seq', '5', '--max', '2'])
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(calls[0], 'scalar 0 2 1 256')
        self.assertEqual(calls[1], 'method 114 nin=3 1 5 2 outbytes=384')
        lines = result.stdout.splitlines()
        self.assertEqual(lines, ['[101] [I] hello ring 2', '[102] [E] quote " and \\ and   tab'])

    def test_json_dump(self):
        result, calls = self.run_cli(['--json'])
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(calls[1], 'method 114 nin=3 1 0 64 outbytes=12288')
        doc = json.loads(result.stdout)
        self.assertEqual(doc['magic'], 'PHL1')
        self.assertEqual(doc['last_seq'], 102)
        self.assertEqual(doc['first_seq'], 101)
        self.assertEqual(doc['count'], 2)
        self.assertEqual(doc['capacity'], 64)
        self.assertEqual(doc['copied'], 2)
        self.assertEqual(doc['entries'][0], {'seq': 101, 'level': 'I', 'text': 'hello ring 64'})
        self.assertEqual(doc['entries'][1]['text'], 'quote " and \\ and \t tab')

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


if __name__ == '__main__':
    unittest.main()
