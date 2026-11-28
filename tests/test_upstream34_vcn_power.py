#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""The build34 VCN power candidate, on the CPU only: no kext is built, installed or loaded and no register is read.

The candidate is checked three ways. Its source: the exact baseline plus the two allow-list rows and the two message
ids, nothing else. Its behaviour: the real `doDbgSmu` function is extracted from the candidate and compiled against a
fake owner, where 0x06 / 0x07 now reach smuMessage() while every other id is still refused before the mailbox.
Its reversibility: removing the inserted rows gives back the baseline byte for byte.
"""

import importlib.util
import json
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location('vcn_power', ROOT / 'tools/upstream34_layout/vcn_power.py')
vcn_power = importlib.util.module_from_spec(spec)
spec.loader.exec_module(vcn_power)

FAKE = r"""
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include "PhxNativeABI.h"
using IOReturn = int;
constexpr IOReturn kIOReturnSuccess = 0, kIOReturnUnsupported = 1, kIOReturnNotPrivileged = 2,
                  kIOReturnBadArgument = 3, kIOReturnNotPermitted = 4;
struct IOExternalMethodArguments {
    const uint64_t *scalarInput;
    uint64_t *scalarOutput;
    uint32_t scalarInputCount, scalarOutputCount;
};
// What the real function's owner provides. `sent` counts the messages that reached the mailbox.
static struct FakeOwner {
    bool debug = true;
    unsigned sent = 0;
    uint32_t lastMsg = 0, lastArg = 0;
    bool debugEnabled() const { return debug; }
    IOReturn smuMessage(uint32_t msg, uint32_t arg, uint32_t *resp, uint32_t *after) {
        sent++;
        lastMsg = msg;
        lastArg = arg;
        *resp = 1;
        *after = 0;
        return kIOReturnSuccess;
    }
} fakeOwner;
#define PhxBringup FakeOwner
// The real function is a member of IOAccelPhxNativeClient and reads `owner->` and `privileged`.
struct IOAccelPhxNativeClient {
    FakeOwner *owner{&fakeOwner};
    bool privileged = true;
    uint32_t reply = 0;
    bool shape(IOExternalMethodArguments *a, unsigned in, unsigned out, unsigned, unsigned) {
        return a->scalarInputCount == in && a->scalarOutputCount == out;
    }
    IOReturn doDbgSmu(IOExternalMethodArguments *a);
    IOReturn run(uint32_t msg, uint32_t arg) {
        uint64_t in[2] = {msg, arg}, out[2] = {7, 7};
        IOExternalMethodArguments a{in, out, 2, 2};
        const IOReturn r = doDbgSmu(&a);
        reply = (uint32_t)out[0];
        return r;
    }
};
// PHX34_VCN_POWER_FUNCTION
int main() {
    IOAccelPhxNativeClient c;
    unsigned refused = 0;
    // The two VCN power messages reach the owner's mailbox, with the reply intact.
    for (const uint32_t msg : {PHX_PPSMC_PowerUpVcn, PHX_PPSMC_PowerDownVcn}) {
        fakeOwner.sent = 0;
        fakeOwner.lastMsg = 99;
        if (c.run(msg, 0) != kIOReturnSuccess || fakeOwner.sent != 1 || fakeOwner.lastMsg != msg || c.reply != 1) {
            std::printf("FAIL 0x%x did not reach the mailbox\n", msg);
            return 1;
        }
    }
    // Linux passes the VCN instance in the argument's upper half; the selector must not narrow it.
    fakeOwner.sent = 0;
    if (c.run(PHX_PPSMC_PowerUpVcn, 1u << 16) != kIOReturnSuccess || fakeOwner.lastArg != 1u << 16) {
        std::printf("FAIL the instance argument was not passed through\n");
        return 1;
    }
    // Every id the allow-list does not name is refused before the mailbox, exactly as on the baseline.
    for (uint32_t msg = 0; msg < 0x100; msg++) {
        if (PHX34_VCN_POWER_ALLOWED(msg))
            continue;
        fakeOwner.sent = 0;
        if (c.run(msg, 0) != kIOReturnNotPermitted || fakeOwner.sent != 0) {
            std::printf("FAIL 0x%x is not refused\n", msg);
            return 1;
        }
        refused++;
    }
    // The other gates still come first.
    c.privileged = false;
    fakeOwner.sent = 0;
    if (c.run(PHX_PPSMC_PowerUpVcn, 0) != kIOReturnNotPrivileged || fakeOwner.sent != 0) {
        std::printf("FAIL privilege gate\n");
        return 1;
    }
    c.privileged = true;
    fakeOwner.debug = false;
    if (c.run(PHX_PPSMC_PowerUpVcn, 0) != kIOReturnUnsupported || fakeOwner.sent != 0) {
        std::printf("FAIL debug gate\n");
        return 1;
    }
    fakeOwner.debug = true;
    fakeOwner.sent = 0;
    uint64_t in[2] = {PHX_PPSMC_PowerUpVcn, 0}, out[2] = {7, 7};
    IOExternalMethodArguments wide{in, out, 2, 1};
    if (c.doDbgSmu(&wide) != kIOReturnBadArgument || fakeOwner.sent != 0) {
        std::printf("FAIL shape gate\n");
        return 1;
    }
    std::printf("{\"passed\": true, \"power_messages\": 2, \"refused_ids\": %u, \"GPU_executed\": false}\n", refused);
    return 0;
}
"""
# `names` are the ids the switch names; every one of them must pass, so the test enumerates them from the function
# itself instead of retyping the list.
def allowed_macro(names):
    return 'static inline bool PHX34_VCN_POWER_ALLOWED(uint32_t msg) { return ' + ' || '.join(
        'msg == %s' % name for name in names) + '; }'

# The ids the baseline allow-list names, from the candidate's own switch, so the list is read and not retyped.
ALLOWED = lambda ids: ' || '.join('msg == %s' % name for name in ids)


class VcnPowerCandidate(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.driver = (ROOT / vcn_power.DRIVER).read_bytes()
        cls.abi = (ROOT / vcn_power.ABI).read_bytes()

    def test_the_baseline_is_untouched(self):
        # The candidate lives beside the build34 driver; the driver itself is still the exact accepted baseline.
        self.assertEqual(vcn_power.sha(self.driver), vcn_power.BASELINE[vcn_power.DRIVER])

    def test_the_candidate_adds_exactly_two_rows_and_two_ids(self):
        cand = vcn_power.candidate_sources(self.driver, self.abi)
        new_driver = cand[vcn_power.DRIVER].decode()
        new_abi = cand[vcn_power.ABI].decode()
        self.assertEqual(new_driver.replace('    case PHX_PPSMC_PowerUpVcn:\n    case PHX_PPSMC_PowerDownVcn:\n', ''),
                         self.driver.decode())
        self.assertEqual(len(new_driver.splitlines()) - len(self.driver.decode().splitlines()), 2)
        self.assertEqual(new_abi.replace(vcn_power.ABI_INSERT, ''), self.abi.decode())
        self.assertEqual(len(new_abi.splitlines()) - len(self.abi.decode().splitlines()), 2)
        # The rows sit in the debug SMU allow-list and nowhere else.
        listing = new_driver[new_driver.index('IOReturn IOAccelPhxNativeClient::doDbgSmu('):
                             new_driver.index('IOReturn IOAccelPhxNativeClient::doDbgPspRing(')]
        self.assertIn('case PHX_PPSMC_PowerUpVcn:\n    case PHX_PPSMC_PowerDownVcn:\n        break;', listing)
        self.assertEqual(new_driver.count('PHX_PPSMC_PowerUpVcn'), 1)
        self.assertEqual(new_driver.count('PHX_PPSMC_PowerDownVcn'), 1)
        # The ids are Linux smu_v13_0_4_ppsmc.h's.
        ids = dict(re.findall(r'^#define (PHX_PPSMC_\w+)\s+(0x[0-9A-Fa-f]+)u', new_abi, re.M))
        self.assertEqual(ids['PHX_PPSMC_PowerUpVcn'], '0x07')
        self.assertEqual(ids['PHX_PPSMC_PowerDownVcn'], '0x06')
        # The candidate is a fixed artifact: the same inputs give the same bytes, so it can be recorded by hash.
        again = vcn_power.candidate_sources(self.driver, self.abi)
        self.assertEqual(again, cand)

    def test_any_other_driver_is_refused(self):
        changed = self.driver.replace(b'    case PHX_PPSMC_SetSoftMaxSocclkByFreq:\n',
                                      b'    case PHX_PPSMC_SetSoftMaxSocclkByFreq: /* x */\n', 1)
        self.assertNotEqual(changed, self.driver)
        with self.assertRaises(ValueError):
            vcn_power.candidate_driver(changed)
        with self.assertRaises(ValueError):
            vcn_power.candidate_driver(self.driver + b'\n')

    def test_the_real_allow_list_function_with_cpu_fakes(self):
        compiler = shutil.which('clang++') or shutil.which('g++')
        self.assertIsNotNone(compiler, 'a C++ compiler is required for the CPU fixture')
        cand = vcn_power.candidate_sources(self.driver, self.abi)
        driver = cand[vcn_power.DRIVER].decode()
        signature = 'IOReturn IOAccelPhxNativeClient::doDbgSmu('
        start = driver.index(signature)
        function = driver[start:driver.index('\n}\n', start) + 3]
        baseline = self.driver.decode()
        bstart = baseline.index(signature)
        base_function = baseline[bstart:baseline.index('\n}\n', bstart) + 3]
        # The switch names the ids it lets through; the fake test refuses to enumerate them by hand.
        names = re.findall(r'case (PHX_PPSMC_\w+):', function)
        self.assertEqual(names.count('PHX_PPSMC_PowerUpVcn'), 1)
        self.assertIn('PHX_PPSMC_SetHardMinSocclkByFreq', names)
        self.assertEqual(len(names), len(set(names)), 'the allow-list names each id once')
        fake = FAKE.replace('// PHX34_VCN_POWER_FUNCTION', allowed_macro(names) + '\n// PHX34_VCN_POWER_FUNCTION')
        self.assertIn('msg == PHX_PPSMC_PowerUpVcn ||', fake)
        with tempfile.TemporaryDirectory() as tmp:
            tmp = Path(tmp)
            # The ABI header includes "../amd/phx_topology.h", so the fixture reproduces that layout: the candidate ABI
            # under src/phxbringup, the real (unmodified) topology header beside it. The kext directory is never written.
            # phx_topology.h includes only <stdint.h>, so it is the one file that layout needs.
            self.assertEqual(re.findall(r'^#include\s+"', (ROOT / 'src/amd/phx_topology.h').read_text(), re.M), [])
            (tmp / 'src/amd').mkdir(parents=True)
            include = tmp / 'src/phxbringup'
            include.mkdir()
            shutil.copyfile(ROOT / 'src/amd/phx_topology.h', tmp / 'src/amd/phx_topology.h')
            (include / 'PhxNativeABI.h').write_bytes(cand[vcn_power.ABI])
            results = {}
            for label, body in (('candidate', function), ('baseline', base_function)):
                src = tmp / (label + '.cpp')
                src.write_text(fake.replace('// PHX34_VCN_POWER_FUNCTION', body))
                binary = tmp / label
                built = subprocess.run(
                    [compiler, '-std=c++17', '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined',
                     '-fno-sanitize-recover=all', '-I' + str(tmp / 'src/phxbringup'), str(src), '-o', str(binary)],
                    capture_output=True, text=True, timeout=180)
                self.assertEqual(built.returncode, 0, label + ' fixture did not compile:\n' + built.stderr)
                run = subprocess.run([str(binary)], capture_output=True, text=True, timeout=60)
                results[label] = run
            # The candidate lets the two power messages through and refuses every other id.
            self.assertEqual(results['candidate'].returncode, 0, results['candidate'].stdout + results['candidate'].stderr)
            row = json.loads(results['candidate'].stdout)
            self.assertTrue(row['passed'] and row['GPU_executed'] is False)
            # The baseline, through the same fixture, refuses them: the candidate is what changes the behaviour.
            self.assertNotEqual(results['baseline'].returncode, 0)
            self.assertIn('did not reach the mailbox', results['baseline'].stdout)


if __name__ == '__main__':
    unittest.main()
