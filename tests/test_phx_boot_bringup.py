#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""phx_boot_bringup against a fake PhxBringup connection: it speaks selector 128 with exactly two scalars
(op, flags), never more, and it checks its own arguments before any I/O."""
from pathlib import Path
import os
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
TOOLS = ROOT / 'tools/phxctl'

FAKE_IOKIT = r'''
#include <IOKit/IOKitLib.h>
#include <mach/mach.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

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
    fprintf(f, "call %u nin=%u", sel, nin);
    for (uint32_t i = 0; i < nin; i++) fprintf(f, " %llu", (unsigned long long)in[i]);
    fputc('\n', f);
    fclose(f);
    if (sel == 0) {
        out[0] = 0x00010000; out[1] = 36; out[2] = 0; out[3] = 0; *nout = 4;
        return getenv("FAKE_HELLO_KR") ? (kern_return_t)strtoul(getenv("FAKE_HELLO_KR"), NULL, 0) : 0;
    }
    kern_return_t kr = getenv("FAKE_KR") ? (kern_return_t)strtoul(getenv("FAKE_KR"), NULL, 0) : 0;
    if (kr) return kr;
    /* geometry/status words: distinguishable per slot */
    for (int i = 0; i < 8; i++) out[i] = (uint64_t)(0x1000 + i + (in[0] == 0 ? 0 : 0));
    if (in[0] == 0) {   /* layout */
        out[0] = 0x8000000000ull; out[1] = 0x780000000ull; out[2] = 0x100000000ull;
        out[3] = 0x10000000ull; out[4] = 0x782400000ull; out[5] = 0x782440000ull;
        out[6] = 0x788000000ull; out[7] = 1;
    } else if (in[0] == 3 || in[0] == 1) {   /* status / bootstrap reply */
        out[0] = 2; out[1] = 9; out[2] = 10; out[3] = 20; out[4] = 4; out[5] = 0x1b; out[6] = 3; out[7] = 1;
    }
    *nout = 8;
    f = log();
    fprintf(f, "out"); for (int i = 0; i < 8; i++) fprintf(f, " %llu", (unsigned long long)out[i]);
    fputc('\n', f); fclose(f);
    return 0;
}
'''


class PhxBootBringupCli(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.base = Path(tempfile.mkdtemp())
        compiler = shutil.which('clang') or shutil.which('cc')
        if not compiler:
            raise RuntimeError('C compiler required for CLI regression tests')
        (cls.base / 'fake.c').write_text(FAKE_IOKIT)
        subprocess.run([compiler, '-std=gnu11', '-O2', '-Wall', '-Wextra', '-Werror', '-c',
                        str(TOOLS / 'phx_boot_bringup.c'), '-o', str(cls.base / 'tool.o')],
                       check=True, capture_output=True, text=True)
        subprocess.run([compiler, '-std=gnu11', '-O2', '-w', '-framework', 'IOKit', str(cls.base / 'fake.c'),
                        str(cls.base / 'tool.o'), '-o', str(cls.base / 'phx_boot_bringup')],
                       check=True, capture_output=True, text=True)
        cls.events = cls.base / 'events'

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.base, ignore_errors=True)

    def run_cli(self, args, **env):
        self.events.write_text('')
        result = subprocess.run([str(self.base / 'phx_boot_bringup')] + args, capture_output=True, text=True,
                                timeout=10, env=dict(os.environ, EVENTS=str(self.events), **env))
        lines = self.events.read_text().splitlines()
        calls = [line.split() for line in lines if line.startswith('call ')]
        return result, calls

    def test_bad_arguments_never_reach_io(self):
        for args in (['bogus'], ['layout', 'extra'], ['status', '1'], ['claim', '1'], ['boot', '--bogus'], []):
            result, calls = self.run_cli(args)
            self.assertEqual(1, result.returncode, (args, result.stdout, result.stderr))
            self.assertEqual([], calls, args)

    def test_layout_op_is_read_only_with_two_scalars(self):
        result, calls = self.run_cli(['layout'])
        self.assertEqual(0, result.returncode, result.stderr)
        self.assertEqual(2, len(calls))
        self.assertEqual(['call', '0', 'nin=2', '1', '256'], calls[0])          # HELLO ABI 1 + MINOR
        self.assertEqual(['call', '128', 'nin=2', '0', '0'], calls[1])          # op LAYOUT, flags 0
        self.assertIn('geometry_valid=1', result.stdout)
        self.assertIn('mc_base=0x8000000000', result.stdout)

    def test_boot_and_sdma_flag(self):
        result, calls = self.run_cli(['boot'])
        self.assertEqual(0, result.returncode, result.stderr)
        self.assertEqual(['call', '128', 'nin=2', '1', '0'], calls[1])
        self.assertIn('state=2(succeeded)', result.stdout)
        self.assertIn('boot: ok', result.stdout)
        result, calls = self.run_cli(['boot', '--sdma'])
        self.assertEqual(0, result.returncode, result.stderr)
        self.assertEqual(['call', '128', 'nin=2', '1', '1'], calls[1])          # UNHALT_SDMA

    def test_claim_and_status_ops(self):
        result, calls = self.run_cli(['claim'])
        self.assertEqual(0, result.returncode, result.stderr)
        self.assertEqual(['call', '128', 'nin=2', '2', '0'], calls[1])
        self.assertIn('claim: ok', result.stdout)
        result, calls = self.run_cli(['status'])
        self.assertEqual(0, result.returncode, result.stderr)
        self.assertEqual(['call', '128', 'nin=2', '3', '0'], calls[1])
        self.assertIn('phase=9', result.stdout)

    def test_refusals_map_to_exit_codes(self):
        result, _ = self.run_cli(['boot'], FAKE_KR='0xe00002c1')
        self.assertEqual(77, result.returncode)
        self.assertIn('not root', result.stderr)
        for code in ('0xe00002c2', '0xe00002c7', '0xe00002d5', '0xe00002c9'):
            result, _ = self.run_cli(['boot'], FAKE_KR=code)
            self.assertEqual(74, result.returncode, code)
            self.assertNotIn('ok', result.stdout)


if __name__ == '__main__':
    unittest.main()
