#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""phxaux against a fake PhxBringup connection: arguments are checked before any I/O, and a
reply the hardware must not give (an AUX answer longer than the request, or a write answered with data) is refused
instead of written past the 16-byte stack buffer."""
from pathlib import Path
import os
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
TOOLS = ROOT / 'tools/phxctl'

# every IOKit call phxaux.c makes; selector 108 (DBG_WRITE_REG) records [sel, reg, value], reads answer from AUX_STATUS
FAKE_IOKIT = r'''
#include <IOKit/IOKitLib.h>
#include <mach/mach.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
/* The IOKit calls phxaux makes, with the real prototypes: selector 0 (hello), 2 (READREGS), 108 (DBG_WRITE_REG, which
   reads the register back). Every call is recorded; AUX<n> answers as an enabled, software-owned, done engine. */
static FILE *log(void) { FILE *f = fopen(getenv("EVENTS"), "a"); return f; }
io_service_t IOServiceGetMatchingService(mach_port_t port, CFDictionaryRef matching) { return 1; }
CFMutableDictionaryRef IOServiceMatching(const char *name) { return NULL; }
kern_return_t IOServiceOpen(io_service_t service, task_t task, uint32_t type, io_connect_t *c) { *c = 1; return 0; }
kern_return_t IOServiceClose(io_connect_t c) { return 0; }
kern_return_t IOObjectRelease(io_object_t o) { return 0; }
kern_return_t IOConnectCallMethod(mach_port_t c, uint32_t sel, const uint64_t *in, uint32_t nin,
                                  const void *sin, size_t sinlen, uint64_t *out, uint32_t *nout,
                                  void *sout, size_t *soutlen) {
    FILE *f = log(); if (!f) return kIOReturnError;
    fprintf(f, "%u", sel); for (uint32_t i = 0; i < nin; i++) fprintf(f, " %llu", (unsigned long long)in[i]);
    fputc('\n', f); fclose(f);
    /* phxaux's hello takes its scalar outputs through out[] (hout[4], hn = 4) */
    if (sel == 0) { out[0] = 1; out[1] = 0; out[2] = 0; out[3] = 0; *nout = 4; return 0; }
    uint32_t v = 0;
    if (sel == 108) v = (uint32_t)in[1];
    else {
        /* AUX<n> register block: CONTROL enabled, ARB granted to software, SW_STATUS done (bit 0) with
           AUX_STATUS_BYTES reply bytes (default 2 = one data byte + the count's offset; more = a reply longer than
           asked for), SW_DATA: byte 0 is the header with reply code 0 (AUX_ACK) */
        const unsigned off = (uint32_t)in[0] - (0x34c0 + 0x1f50);
        switch (off % 0x1c) {
        case 0: v = 1; break;
        case 2: v = 1u << 2; break;
        case 4: v = 1u | ((strtoul(getenv("AUX_STATUS_BYTES") ? getenv("AUX_STATUS_BYTES") : "2", 0, 0) & 0x1f) << 24); break;
        case 6: v = 0x80000000u | (1u << 4); break;
        }
    }
    /* phxaux reads a dword through the struct output (rd: &v, &sz with sz = 4 bytes) and the debug write's read-back
       through the scalar output (wr: out[1], &n with n = 1) */
    if (sout && soutlen && *soutlen >= 4) { *(uint32_t *)sout = v; *soutlen = 4; }
    if (out && nout && *nout >= 1) { out[0] = v; *nout = 1; }
    return 0;
}
'''


class PhxctlCli(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.base = Path(tempfile.mkdtemp())
        cls.events = cls.base / 'events'
        compiler = shutil.which('clang') or shutil.which('cc')
        if not compiler:
            raise RuntimeError('C compiler required for CLI regression tests')
        (cls.base / 'fake.c').write_text(FAKE_IOKIT)
        # the production file alone is held to -Wall -Wextra -Werror; the fake is compiled without warnings
        subprocess.run([compiler, '-std=gnu11', '-O2', '-Wall', '-Wextra', '-Werror', '-c',
                        str(TOOLS / 'phxaux.c'), '-o', str(cls.base / 'phxaux.o')],
                       check=True, capture_output=True, text=True)
        subprocess.run([compiler, '-std=gnu11', '-O2', '-w', '-framework', 'IOKit', str(cls.base / 'fake.c'),
                        str(cls.base / 'phxaux.o'), '-o', str(cls.base / 'phxaux')],
                       check=True, capture_output=True, text=True)

    def run_cli(self, name, args, **env):
        self.events.write_text('')
        result = subprocess.run([str(self.base / name)] + args, capture_output=True, text=True, timeout=10,
                                env=dict(os.environ, EVENTS=str(self.events), **env))
        calls = [list(map(int, line.split())) for line in self.events.read_text().splitlines()]
        return result, calls


class PhxauxArguments(PhxctlCli):
    def test_aux_rejects_bad_arguments_before_io(self):
        for args in (['-a', '5', 'scan'], ['-a', '-1', 'scan'], ['read', '0x100000'],
                     ['write', '0x721', '256'], ['write', '0x721', 'oops'],
                     ['read', '0x700', '1junk'], ['scan', 'extra'], ['read', '0xfffff', '2'],
                     ['-a', '0', 'read', '0x700', '0'], ['-a', '0', 'read', '0x700', '17'], ['-a', '', 'scan'],
                     ['read', '0x700', '16', 'extra'], ['write'], ['write', '0x721'], ['bogus']):
            with self.subTest(args=args):
                result, calls = self.run_cli('phxaux', args)
                self.assertEqual(result.returncode, 2, result.stdout + result.stderr)
                self.assertEqual(calls, [])

    def test_aux_rejects_reply_larger_than_read_buffer(self):
        result, calls = self.run_cli('phxaux', ['read', '0x700', '16'], AUX_STATUS_BYTES='31')
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertNotIn('0x00700:', result.stdout)
        self.assertIn('invalid AUX reply length', result.stderr)
        # the engine is still handed back (AUX_SW_DONE_USING_AUX_REG) after the refused reply
        self.assertTrue(any(c[0] == 108 and c[1] == 0x34c0 + 0x1f50 + 2 and c[2] & (1 << 17) for c in calls))

    def test_aux_rejects_write_answered_with_data(self):
        result, _ = self.run_cli('phxaux', ['write', '0x721', '0x80'], AUX_STATUS_BYTES='5')
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn('invalid AUX reply length', result.stderr)

    def test_aux_engine_selects_the_engines_registers(self):
        result, calls = self.run_cli('phxaux', ['-a', '3', 'read', '0x700', '1'])
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn('0x00700:', result.stdout)
        self.assertTrue(any(c[0] == 2 and c[1] == 0x34c0 + 0x1f50 + 3 * 0x1c + 0 for c in calls))
        self.assertFalse(any(c[0] == 2 and c[1] == 0x34c0 + 0x1f50 + 4 * 0x1c for c in calls))

    def test_aux_scan_reads_the_five_engines_and_closes(self):
        result, calls = self.run_cli('phxaux', ['scan'])
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stdout.count('AUX'), 5)
        aux_reads = {c[1] for c in calls if c[0] == 2 and 0x34c0 + 0x1f50 <= c[1] < 0x34c0 + 0x1f50 + 5 * 0x1c}
        self.assertEqual(len(aux_reads), 5 * 3)


if __name__ == '__main__':
    unittest.main()
