#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""phx_boot_bringup against a fake PhxBringup connection: selector 128 with exactly two scalars (op, flags),
selector 129 with three scalars plus at most 4 KiB of structure input, and argument/firmware checks before I/O."""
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
static uint32_t fnv1a(const void *p, size_t n)
{
    const unsigned char *b = (const unsigned char *)p;
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < n; i++) { h ^= b[i]; h *= 16777619u; }
    return h;
}
kern_return_t IOConnectCallMethod(mach_port_t c, uint32_t sel, const uint64_t *in, uint32_t nin,
                                  const void *inStruct, size_t inSize, uint64_t *out, uint32_t *nout,
                                  void *outStruct, size_t *outSize)
{
    (void)c; (void)outStruct; (void)outSize;
    FILE *f = log();
    if (!f) return kIOReturnError;
    if (sel != 129 || nin != 3 || !in) {
        fprintf(f, "badmethod %u %u\n", sel, nin);
        fclose(f);
        return kIOReturnBadArgument;
    }
    fprintf(f, "fw %u %u %u %u %zu %08x\n", (unsigned)in[0], (unsigned)in[1], (unsigned)in[2],
            nin, inSize, inSize ? fnv1a(inStruct, inSize) : 0u);
    fclose(f);
    kern_return_t kr = getenv("FAKE_FW_KR") ? (kern_return_t)strtoul(getenv("FAKE_FW_KR"), NULL, 0) : 0;
    if (kr) return kr;
    for (int i = 0; i < 8; i++) out[i] = 0;
    if (in[0] == 5 || in[0] == 4) {   /* STATUS / FINALIZE */
        out[0] = 3; out[1] = 0x1ffffu; out[2] = 1; out[3] = 5; out[4] = 0; out[5] = 2304; out[6] = 17;
    } else {
        out[0] = 2; out[1] = 0; out[2] = 1; out[3] = in[0]; out[4] = 0; out[5] = 2304; out[6] = 0;
    }
    *nout = 8;
    return 0;
}
'''


FW_FILES = {
    'psp_13_0_4_toc.bin': 2560,
    'gc_11_0_1_pfp.bin': 263424,
    'gc_11_0_1_me.bin': 263424,
    'gc_11_0_1_mec.bin': 268160,
    'sdma_6_0_1.bin': 34560,
    'gc_11_0_1_mes_2.bin': 266976,
    'gc_11_0_1_mes1.bin': 235600,
    'gc_11_0_1_imu.bin': 132352,
    'gc_11_0_1_rlc.bin': 157040,
}
# (file, fileOffset, fwType, bufOffset, size) in bringup5.sh `L` order.
FW_ENTRIES = [
    ('gc_11_0_1_pfp.bin', 256, 2, 0x000000, 263168),
    ('gc_11_0_1_me.bin', 256, 1, 0x100000, 263168),
    ('gc_11_0_1_mec.bin', 256, 4, 0x200000, 267008),
    ('sdma_6_0_1.bin', 256, 71, 0x380000, 17408),
    ('sdma_6_0_1.bin', 17664, 72, 0x3C0000, 16896),
    ('gc_11_0_1_mes_2.bin', 256, 33, 0x400000, 135648),
    ('gc_11_0_1_mes_2.bin', 135904, 34, 0x440000, 131072),
    ('gc_11_0_1_mes1.bin', 256, 81, 0x480000, 104272),
    ('gc_11_0_1_mes1.bin', 104528, 82, 0x4C0000, 131072),
    ('gc_11_0_1_imu.bin', 256, 68, 0x500000, 66048),
    ('gc_11_0_1_imu.bin', 66304, 69, 0x600000, 66048),
    ('gc_11_0_1_rlc.bin', 25344, 20, 0x700000, 2560),
    ('gc_11_0_1_rlc.bin', 27904, 21, 0x720000, 21104),
    ('gc_11_0_1_rlc.bin', 49008, 26, 0x800000, 66048),
    ('gc_11_0_1_rlc.bin', 115056, 48, 0x840000, 33280),
    ('gc_11_0_1_rlc.bin', 148336, 25, 0x880000, 8704),
    ('gc_11_0_1_rlc.bin', 256, 8, 0x300000, 25088),
]
FW_TOC_OFFSET = 256
FW_TOC_SIZE = 2304
FW_CHUNK = 4096


def fnv1a(data):
    h = 2166136261
    for b in data:
        h = ((h ^ b) * 16777619) & 0xffffffff
    return h


def fw_bytes(name, index):
    size = FW_FILES[name]
    return bytes(((i * 31) + index * 17) & 0xff for i in range(size))


def write_fw_dir(directory, omit=None, mutate=None):
    directory.mkdir(parents=True, exist_ok=True)
    for index, (name, size) in enumerate(FW_FILES.items()):
        if name == omit:
            continue
        data = fw_bytes(name, index) if mutate is None else mutate(name, fw_bytes(name, index))
        if data is not None:
            (directory / name).write_bytes(data)
    return directory


def expected_stage_calls():
    """The exact selector 129 call sequence for one successful stage-fw: (op, arg0, arg1, len, hash)."""
    data = {name: fw_bytes(name, i) for i, name in enumerate(FW_FILES)}
    out = []
    def chunks(slot, blob):
        for off in range(0, len(blob), FW_CHUNK):
            part = blob[off:off + FW_CHUNK]
            out.append((1, slot, off, len(part), fnv1a(part)))
    chunks(0, data['psp_13_0_4_toc.bin'][FW_TOC_OFFSET:FW_TOC_OFFSET + FW_TOC_SIZE])
    out.append((2, 0, 0, 0, 0))
    for index, (name, offset, _fwtype, _bufoff, size) in enumerate(FW_ENTRIES):
        chunks(index + 1, data[name][offset:offset + size])
        out.append((3, index, 0, 0, 0))
    out.append((4, 0, 0, 0, 0))
    return out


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

    def run_cli_raw(self, args, **env):
        self.events.write_text('')
        result = subprocess.run([str(self.base / 'phx_boot_bringup')] + args, capture_output=True, text=True,
                                timeout=30, env=dict(os.environ, EVENTS=str(self.events), **env))
        lines = self.events.read_text().splitlines()
        calls = [line.split() for line in lines if line.startswith('call ')]
        fw = [line.split() for line in lines if line.startswith('fw ')]
        return result, calls, fw

    def run_cli(self, args, **env):
        result, calls, _fw = self.run_cli_raw(args, **env)
        return result, calls

    def test_bad_arguments_never_reach_io(self):
        for args in (['bogus'], ['layout', 'extra'], ['status', '1'], ['claim', '1'], ['boot', '--bogus'],
                     [], ['stage-fw'], ['stage-fw', '--fw-dir'], ['stage-fw', '--fw-dir', '/tmp', '--x'],
                     ['stage-fw', '--fw-dir', '/a', '--fw-dir', '/b'], ['fw-status', 'extra']):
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

    def test_fw_status_is_read_only_with_three_scalars_and_no_struct(self):
        result, calls, fw = self.run_cli_raw(['fw-status'])
        self.assertEqual(0, result.returncode, result.stderr)
        self.assertEqual([['call', '0', 'nin=2', '1', '256']], calls)
        self.assertEqual([['fw', '5', '0', '0', '3', '0', '00000000']], fw)
        self.assertIn('phase=3(done)', result.stdout)
        self.assertIn('loaded_mask=0x1ffff', result.stdout)
        self.assertIn('loaded_entries=17', result.stdout)
        self.assertIn('geometry_valid=1', result.stdout)
        self.assertIn('toc_staged=2304', result.stdout)
        self.assertIn('last_step=5', result.stdout)
        self.assertIn('last_error=0', result.stdout)

    def test_stage_fw_stages_the_fixed_files_in_bringup5_order(self):
        fwdir = write_fw_dir(self.base / 'fw-valid')
        result, calls, fw = self.run_cli_raw(['stage-fw', '--fw-dir', str(fwdir)])
        self.assertEqual(0, result.returncode, result.stderr)
        self.assertEqual([['call', '0', 'nin=2', '1', '256']], calls)   # no selector 128 on this command
        parsed = [(int(f[1]), int(f[2]), int(f[3]), int(f[5]), int(f[6], 16)) for f in fw]
        self.assertEqual(expected_stage_calls(), parsed)
        self.assertNotIn('badmethod', self.events.read_text())
        self.assertIn('stage-fw: ok', result.stdout)
        self.assertIn('phase=3(done)', result.stdout)
        self.assertIn('loaded_entries=17', result.stdout)

    def test_stage_fw_rejects_symlinks_short_padded_and_missing_files_before_io(self):
        cases = []
        # symlink in place of one firmware file
        d = write_fw_dir(self.base / 'fw-symlink', omit='sdma_6_0_1.bin')
        (d / 'sdma_6_0_1.bin').symlink_to(d / 'gc_11_0_1_pfp.bin')
        cases.append(('symlink', d))
        # short file
        d = write_fw_dir(self.base / 'fw-short', mutate=lambda n, b: b[:-1] if n == 'gc_11_0_1_imu.bin' else b)
        cases.append(('short', d))
        # padded/wrong size
        d = write_fw_dir(self.base / 'fw-padded', mutate=lambda n, b: b + b'\0' if n == 'gc_11_0_1_rlc.bin' else b)
        cases.append(('padded', d))
        # missing file
        d = write_fw_dir(self.base / 'fw-missing', omit='gc_11_0_1_mes1.bin')
        cases.append(('missing', d))
        # gc_11_0_1_mec.bin truncated to the pre-fix 267264 B (the live EX_FW_REJECTED regression)
        d = write_fw_dir(self.base / 'fw-mec-old-size',
                         mutate=lambda n, b: b[:267264] if n == 'gc_11_0_1_mec.bin' else b)
        cases.append(('mec-267264', d))
        # gc_11_0_1_mec.bin padded one byte past the real 268160 B
        d = write_fw_dir(self.base / 'fw-mec-padded',
                         mutate=lambda n, b: b + b'\0' if n == 'gc_11_0_1_mec.bin' else b)
        cases.append(('mec-padded', d))
        for label, directory in cases:
            result, calls, fw = self.run_cli_raw(['stage-fw', '--fw-dir', str(directory)])
            self.assertEqual(75, result.returncode, (label, result.stdout, result.stderr))
            self.assertEqual([], calls, label)
            self.assertEqual([], fw, label)
            self.assertNotIn('ok', result.stdout, label)
            self.assertNotIn('stage-fw: ok', result.stdout, label)

    def test_stage_fw_maps_selector_129_refusals(self):
        fwdir = write_fw_dir(self.base / 'fw-refusal')
        result, _calls, fw = self.run_cli_raw(['stage-fw', '--fw-dir', str(fwdir)], FAKE_FW_KR='0xe00002c1')
        self.assertEqual(77, result.returncode, result.stderr)
        self.assertIn('not root', result.stderr)
        self.assertEqual(1, len(fw))                    # refused on the first TOC chunk
        for code in ('0xe00002c2', '0xe00002c7', '0xe00002d5', '0xe00002c9'):
            result, _calls, _fw = self.run_cli_raw(['fw-status'], FAKE_FW_KR=code)
            self.assertEqual(74, result.returncode, code)
            self.assertNotIn('ok', result.stdout)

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
