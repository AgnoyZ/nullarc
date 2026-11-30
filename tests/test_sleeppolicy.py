#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""src/sleeppolicy: PhxSleepPolicy answers 'hibernate' or 'aborts', never S3; its bundle is a Root IOResources kext.

The real policy() body is compiled from PhxSleepPolicy.cpp against a fake kernel surface and run under ASan/UBSan, so
the answers are pinned on the production code rather than on a transcription: hibernatemode on -> kTypeHibernate
whatever else is asked; off -> kTypeAborted unless debug.phxsleep_allow_s3 = 1 concedes a normal sleep; a null
variables or parameters pointer is refused and writes nothing.
"""
from pathlib import Path
import plistlib
import re
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
SRC = ROOT / 'src/sleeppolicy'
POLICY_ANCHOR = 'static IOReturn policy(void *, const PolicyVars *vars, SleepParams *params) {'


def method(source: str, signature: str) -> str:
    """The function whose line starts with `signature`, through its matching closing brace."""
    start = source.index(signature)
    brace = source.index('{', start)
    depth = 0
    for i in range(brace, len(source)):
        if source[i] == '{':
            depth += 1
        elif source[i] == '}':
            depth -= 1
            if depth == 0:
                return source[start:i + 1] + '\n'
    raise ValueError(signature)


class SleepPolicyBundle(unittest.TestCase):
    def test_info_plist_is_a_root_kext_matching_ioreresources(self):
        info = plistlib.loads((SRC / 'Info.plist').read_bytes())
        self.assertEqual(info['CFBundleExecutable'], 'PhxSleepPolicy')
        self.assertEqual(info['CFBundleIdentifier'], 'org.nullarc.PhxSleepPolicy')
        self.assertEqual(info['CFBundlePackageType'], 'KEXT')
        self.assertEqual(info['OSBundleRequired'], 'Root')   # the policy handler must be in before X86PlatformPlugin
        self.assertEqual(set(info['IOKitPersonalities']), {'PhxSleepPolicy'})
        personality = info['IOKitPersonalities']['PhxSleepPolicy']
        self.assertEqual(personality['IOClass'], 'PhxSleepPolicy')
        self.assertEqual(personality['IOProviderClass'], 'IOResources')
        self.assertEqual(personality['IOMatchCategory'], 'PhxSleepPolicy')
        self.assertEqual(personality['IOResourceMatch'], 'IOKit')
        # the kmod declaration in info.c names the same bundle and version
        info_c = (SRC / 'info.c').read_text()
        self.assertIn(f'KMOD_EXPLICIT_DECL({info["CFBundleIdentifier"]}, "{info["CFBundleVersion"]}", _start, _stop)',
                      info_c)

    def test_source_layout_the_build_depends_on(self):
        source = (SRC / 'PhxSleepPolicy.cpp').read_text()
        # the handler is installed through the root domain's platform function, first come first served
        self.assertIn('"IOPMInstallSystemSleepPolicyHandler"', source)
        self.assertEqual(source.count('IOPMInstallSystemSleepPolicyHandler'), 1)
        # the hibernation key is copied from setPowerState(0), by setProperty only (the kernel syncs NVRAM itself)
        self.assertIn('IOHibernateRTCVariables', source)
        copy_key = method(source, 'static void copyKey(void) {')
        self.assertIn('nv->setProperty(k, c)', copy_key)
        self.assertNotIn('sync', copy_key.lower().replace('OSData', ''))
        build = (SRC / 'build.sh').read_text()
        self.assertIn('-fapple-kext -mkernel', build)
        self.assertIn('codesign --force --sign -', build)


class SleepPolicyAnswers(unittest.TestCase):
    def test_policy_hibernates_or_aborts_never_s3(self):
        source = (SRC / 'PhxSleepPolicy.cpp').read_text()
        body = method(source, POLICY_ANCHOR)
        harness = r'''
#include <cassert>
#include <cstdint>
#include <cstring>
#include <cstdio>
#include <initializer_list>
using IOReturn = int; constexpr int kIOReturnSuccess = 0, kIOReturnBadArgument = 0xe00002c2;
#define bzero(p, n) memset((p), 0, (n))
'''
        # the production struct layouts and enum (PolicyVars through the enum, contiguous), then the real policy()
        structs = source[source.index('struct PolicyVars {'):source.index('static int gInstalled')]
        self.assertIn('enum { kTypeAborted = 1', structs)
        self.assertNotIn('SYSCTL', structs)
        harness += structs + 'static int gCalls, gLastType, gLastMode, gAllowS3;\n' + body
        harness += r'''
int main() {
    PolicyVars v; SleepParams p;
    memset(&v, 0, sizeof v); memset(&p, 0xa5, sizeof p);
    // hibernatemode 25 (and 3, 7): hibernate, whatever the capability bits say
    for (uint32_t mode : {25u, 3u, 7u}) {
        v.hibernateMode = mode; v.currentCapability = 0x1234; v.sleepFactors = ~0ull;
        assert(policy(nullptr, &v, &p) == kIOReturnSuccess);
        assert(p.version == 2 && p.sleepType == 4 && p.sleepFlags == 0 && p.ecWakeEvents == 0);
        assert(gLastType == 4 && gLastMode == (int)mode);
    }
    // hibernation off: aborted, even when the policy is asked for a normal sleep
    gAllowS3 = 0;
    for (uint32_t mode : {0u, 2u}) {
        v.hibernateMode = mode;
        assert(policy(nullptr, &v, &p) == kIOReturnSuccess);
        assert(p.sleepType == 1 && gLastType == 1);
    }
    // debug.phxsleep_allow_s3 = 1 concedes the normal sleep the firmware cannot wake from
    gAllowS3 = 1; v.hibernateMode = 0;
    assert(policy(nullptr, &v, &p) == kIOReturnSuccess);
    assert(p.sleepType == 2 && gLastType == 2);
    // a null pointer on either side is refused and leaves the parameters untouched
    gAllowS3 = 0; SleepParams q; memset(&q, 0x5a, sizeof q);
    assert(policy(nullptr, nullptr, &q) == kIOReturnBadArgument);
    assert(policy(nullptr, &v, nullptr) == kIOReturnBadArgument);
    assert(q.sleepType == 0x5a5a5a5a);
    // every answer counted (the two refused calls are not answers)
    assert(gCalls == 6);
    printf("ok\n");
}
'''
        with tempfile.TemporaryDirectory() as temp:
            path = Path(temp) / 'test.cpp'
            path.write_text(harness)
            binary = Path(temp) / 'test'
            subprocess.run(['clang++', '-std=c++17', '-O1', '-g', '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                            str(path), '-o', str(binary)], check=True, capture_output=True)
            result = subprocess.run([str(binary)], check=True, capture_output=True, timeout=20)
            self.assertEqual(result.stdout, b'ok\n')

    def test_sysctls_the_policy_exposes(self):
        source = (SRC / 'PhxSleepPolicy.cpp').read_text()
        for oid, flags in (('phxsleep_installed', 'CTLFLAG_RD'), ('phxsleep_calls', 'CTLFLAG_RD'),
                           ('phxsleep_last_type', 'CTLFLAG_RD'), ('phxsleep_last_mode', 'CTLFLAG_RD'),
                           ('phxsleep_allow_s3', 'CTLFLAG_RW'), ('phxsleep_key_writes', 'CTLFLAG_RD'),
                           ('phxsleep_ecreg', 'CTLFLAG_RD'), ('phxsleep_ecreg_last', 'CTLFLAG_RD'),
                           ('phxsleep_ecreg_now', 'CTLTYPE_INT | CTLFLAG_RW')):
            with self.subTest(oid=oid):
                self.assertEqual(source.count(f'OID_AUTO, {oid},'), 1)
                self.assertRegex(source, re.escape(f'OID_AUTO, {oid},') + r'.*?' + re.escape(flags))
        # every registered oid is spelled out by name in start(): none registered twice, none left out
        registered = re.findall(r'sysctl_register_oid\(&sysctl__debug_phxsleep_(\w+)\);', source)
        self.assertEqual(sorted(registered), sorted(['installed', 'calls', 'last_type', 'last_mode', 'allow_s3',
                                                     'key_writes', 'ecreg', 'ecreg_last', 'ecreg_now']))
        # the EC re-registration can be turned off at the initial power-on only, never after a wake
        self.assertIn('-phxsleepnoecreg', source)
        set_power = method(source, 'IOReturn PhxSleepPolicy::setPowerState(')
        self.assertIn('else if (gEcCall && slept) {', set_power)
        self.assertIn('thread_call_enter_delayed(gEcCall, d);', set_power)


if __name__ == '__main__':
    unittest.main()
