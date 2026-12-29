#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Offline tests for PhxCPPC.kext (src/phxcppc): MSR layout, opt-in defaults, bundle metadata.

The kext changes nothing until told to: start() only reads CPUID/MSRs and raises sysctls; every write path is behind
an explicit `sysctl -w debug.phx_cppc_enable=1` / `phx_cppc_apply=1`. The request-register bitfield work
(MSR_AMD_CPPC_REQ: max [7:0], min [15:8], desired [23:16], EPP [31:24]) is compiled from the real writeOne() body
against a fake MSR file and run under ASan/UBSan, including the "per-CPU own limits" path that prevents a
preferred-core cap and the enable seed that keeps an all-zero request from pinning cores at their lowest clock.
"""
from pathlib import Path
import plistlib
import re
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
SRC = ROOT / 'src/phxcppc'
CPP = SRC / 'PhxCPPC.cpp'
TEXT = CPP.read_text()


def function(source: str, signature: str) -> str:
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


class PhxCPPCTests(unittest.TestCase):
    def test_msr_layout_matches_amd_apm(self):
        # AMD64 APM vol 2 / Linux msr-index.h
        self.assertIn('kMsrCppcCap1 = 0xC00102B0', TEXT)          # MSR_AMD_CPPC_CAP1
        self.assertIn('kMsrCppcEnable = 0xC00102B1', TEXT)        # MSR_AMD_CPPC_ENABLE
        self.assertIn('kMsrCppcReq = 0xC00102B3', TEXT)           # MSR_AMD_CPPC_REQ
        self.assertIn('kMsrHwcr = 0xC0010015', TEXT)             # MSR_K7_HWCR
        self.assertIn('kMsrPStateStat = 0xC0010063', TEXT)        # MSR_K7_PSTATE_STAT (PstateId [2:0])
        # EffFreqRO (CPUID 0x80000007 EDX[10]) switches to the read-only APerf/MPerf mirrors
        self.assertIn('kMsrMperfRo = 0xC00000E7, kMsrAperfRo = 0xC00000E8, kMsrMperf = 0xE7, kMsrAperf = 0xE8', TEXT)
        self.assertIn('(r[3] >> 10) & 1', TEXT)
        self.assertIn('gSupported = (r[1] >> 27) & 1;', TEXT)    # CPUID Fn8000_0008 EBX[27]
        self.assertIn('if (amd && maxExt >= 0x80000008)', TEXT)  # nothing read on a non-AMD CPU
        self.assertIn('kHwcrCpbDis = 1ull << 25', TEXT)           # HWCR.CpbDis

    def test_opt_in_defaults_and_guards(self):
        # Verified production defaults are EPP/max 160, with rescue boot arguments parsed at start.
        self.assertIn('static int gSupported = 0, gEpp = 160, gMin = -1, gMax = 160, gApplied = 0, gEnabled = 0;', TEXT)
        self.assertIn('PE_parse_boot_argn("-phxdytc"', TEXT)
        for handler, guard in (('handleEnable', 'if (v != 1 || !gSupported || gPhxOff)'),
                                ('handleApply', 'if (v != 1 || !gSupported || gPhxOff)'),
                                ('handleBoost', 'if (v != 0 && v != 1)')):
            body = function(TEXT, f'static int {handler}(')
            self.assertIn(guard, body)
            self.assertIn('if (err || !req->newptr)', body)        # a plain read never writes MSRs
        # a CPU without MSR CPPC never starts: no lock, no sysctls, no service
        start = function(TEXT, 'bool PhxCPPC::start(')
        self.assertLess(start.index('if (!gSupported)'), start.index('gLock = IOLockAlloc();'))
        self.assertIn('return false;', start[start.index('if (!gSupported)'):start.index('gLock = IOLockAlloc();')])
        # out-of-range tunables are refused before anything is written
        apply_ = function(TEXT, 'static int handleApply(')
        self.assertIn('if (gEpp > 255) { IOLockUnlock(gLock); return EINVAL; }', apply_)
        self.assertIn('if (gMax < lowest || gMax > highest) { IOLockUnlock(gLock); return EINVAL; }', apply_)
        self.assertIn('if (gMin < lowest || gMin > highest || (gMax >= 0 && gMin > gMax)) { IOLockUnlock(gLock); return EINVAL; }',
                      apply_)
        # desired performance 0 = autonomous selection (EPP mode), never a fixed request
        self.assertIn('keep &= ~0xff0000ull;', apply_)

    def test_sysctls_registered_late_and_removed_on_stop(self):
        oids = re.search(r'static struct sysctl_oid \*const kOids\[\] = \{(.*?)\};', TEXT, re.S).group(1)
        names = re.findall(r'sysctl__debug_(phx_cppc_\w+)', oids)
        self.assertEqual(names, ['phx_cppc_supported', 'phx_cppc_dump', 'phx_cppc_enable', 'phx_cppc_epp',
                                 'phx_cppc_min', 'phx_cppc_max', 'phx_cppc_apply', 'phx_cppc_boost'])
        for name in names:
            self.assertEqual(TEXT.count(f'OID_AUTO, {name},'), 1, name)
            self.assertEqual(TEXT.count(f'&sysctl__debug_{name}'), 1, name)
        # Item 245: runtime ACPI PMF sysctls ride the same late registration list.
        pmf = re.findall(r'sysctl__debug_(phx_pmf_\w+)', oids)
        self.assertEqual(pmf, ['phx_pmf_supported', 'phx_pmf_dytc_ver', 'phx_pmf_dytc_status',
                               'phx_pmf_dytc_mode', 'phx_pmf_dytc_reassert', 'phx_pmf_alib_mw',
                               'phx_pmf_applies', 'phx_pmf_errors', 'phx_pmf_rejected',
                               'phx_pmf_last_err', 'phx_pmf_disarmed'])
        for name in pmf:
            self.assertEqual(TEXT.count(f'OID_AUTO, {name},'), 1, name)
            self.assertEqual(TEXT.count(f'&sysctl__debug_{name}'), 1, name)
        # XNU sysctl_root() spins on EAGAIN: no PMF refusal path may return it.
        self.assertNotIn('return EAGAIN', TEXT)
        self.assertNotIn('kErrEAGAIN', TEXT)
        self.assertIn('kErrEBUSY = 16', (SRC / 'PhxPmfCore.h').read_text())
        self.assertIn('kErrEINVAL = 22', (SRC / 'PhxPmfCore.h').read_text())
        self.assertIn('kErrENOTSUP = 45', (SRC / 'PhxPmfCore.h').read_text())
        # injected by the bootloader, started before BSD: the oids go up from a deferred thread call
        late = function(TEXT, 'void PhxCPPC::late(')
        self.assertIn('for (struct sysctl_oid *o : kOids)\n        sysctl_register_oid(o);', late)
        self.assertIn('thread_call_enter_delayed(regCall, d);', function(TEXT, 'bool PhxCPPC::start('))
        stop = function(TEXT, 'void PhxCPPC::stop(')
        self.assertIn('if (registered)\n        for (struct sysctl_oid *o : kOids)\n            sysctl_unregister_oid(o);', stop)
        self.assertLess(stop.index('thread_call_cancel_wait(regCall);'), stop.index('sysctl_unregister_oid'))

    def test_pmf_bridge_contract_and_build(self):
        # Pure core has no IOKit/libkern dependency; bridge serializes ACPI on its own lock.
        core_h = (SRC / 'PhxPmfCore.h').read_text()
        core_cpp = (SRC / 'PhxPmfCore.cpp').read_text()
        for text in (core_h, core_cpp):
            self.assertNotIn('#include <IOKit', text)
            self.assertNotIn('#include <libkern', text)
            self.assertNotIn('wrmsr', text)
        self.assertIn('kDytcCmdQuery = 0x00000000u', core_h)   # DYTC_CMD_QUERY (0x1 was DYTC_CMD_SET)
        self.assertIn('kDytcCmdGet = 0x00000002u', core_h)
        self.assertIn('kDytcCmdClearMmcOverride = 0x000FB001u', core_h)
        self.assertIn('kDytcCmdDuap = 0x00105001u', core_h)
        self.assertIn('kDytcCmdDupf = 0x0012B001u', core_h)
        self.assertIn('kDytcCmdDubt = 0x0013B001u', core_h)
        self.assertIn('kReassertNoop = 0u', core_h)
        self.assertIn('kReassertDuap = 1u', core_h)
        self.assertIn('kReassertDupf = 2u', core_h)
        self.assertIn('kReassertDubt = 3u', core_h)
        self.assertIn('kAlibFuncPowerLimit = 0x0Cu', core_h)
        self.assertIn('kAlibPacketBytes = 17u', core_h)
        self.assertIn('kAlibMinMw = 15000u', core_h)
        self.assertIn('kAlibMaxMw = 50000u', core_h)
        self.assertIn('kMinWriteCooldownMs = 1000u', core_h)
        self.assertIn('kMaxConsecutiveFailures = 3u', core_h)
        # Item 248: cached DYTC(2) status with a 5000 ms TTL and post-apply refresh.
        self.assertIn('kStatusCacheTtlMs = 5000u', core_h)
        self.assertIn('statusCacheFresh()', core_h)
        self.assertIn('statusRefreshDue()', core_h)
        self.assertIn('commitStatusSuccess(uint32_t raw)', core_h)
        self.assertIn('commitStatusFailure(uint32_t err)', core_h)
        self.assertIn('#include \"PhxPmfCore.h\"', TEXT)
        self.assertIn('static IOLock *gPmfLock = nullptr;', TEXT)
        self.assertIn('static IOLock *gPmfStatusLock = nullptr;', TEXT)
        self.assertIn('IOACPIPlatformDevice *gPmfVpc0', TEXT)
        self.assertIn('evaluateObject("DYTC"', TEXT)
        self.assertIn('evaluateObject("ALIB"', TEXT)
        self.assertIn('validateObject("ALIB")', TEXT)
        self.assertIn('gPmfAlibPresent = sbFound && gPmfSb->validateObject("ALIB") == kIOReturnSuccess;', TEXT)
        self.assertIn('gPmf.setSupported(vpcFound && sbFound && alibFound);', TEXT)
        self.assertIn('if (!gPmfSb || !gPmfAlibPresent || !packet || len == 0)', TEXT)
        # ALIB evaluation discards the ACPI return object via nullptr (no OSObject to leak).
        self.assertIn('evaluateObject("ALIB", nullptr, params, 2)', TEXT)
        # The kext build compiles the pure core and signs the bundle for --deep --strict verification.
        build = (SRC / 'build.sh').read_text()
        self.assertIn('PhxPmfCore.cpp', build)
        self.assertIn('codesign --verify --deep --strict', build)
        # PMF bridge must not touch the CPU MSR path lock or write MSRs.
        pmf = TEXT[TEXT.index('// ---- Item 245'):TEXT.index('class PhxCPPC :')]
        self.assertNotIn('wrmsr', pmf)
        self.assertNotIn('mp_rendezvous', pmf)
        self.assertIn('IOLockLock(gPmfLock)', pmf)

    def test_dytc_status_cache_and_lock_discipline(self):
        # Item 248: dytc_status is served from the TTL cache; a slow DYTC(2) refresh runs on
        # gPmfStatusLock with gPmfLock released, and a concurrent stale reader never blocks.
        handler = function(TEXT, 'static int handlePmfDytcStatus(')
        self.assertIn('if (req->newptr)\n        return EINVAL;', handler)
        self.assertIn('gPmf.statusRefreshDue()', handler)
        self.assertIn('IOLockTryLock(gPmfStatusLock)', handler)
        self.assertIn('pmfDytcEval(nullptr, phxpmf::kDytcCmdGet, &raw)', handler)
        self.assertIn('gPmf.commitStatusSuccess(raw)', handler)
        self.assertIn('gPmf.commitStatusFailure(phxpmf::kErrEIO)', handler)
        eval_pos = handler.index('const bool ok = pmfDytcEval(')
        before = handler[:eval_pos]
        self.assertGreater(before.rindex('IOLockUnlock(gPmfLock)'), before.rindex('IOLockLock(gPmfLock)'),
                           'gPmfLock must not be held across the slow DYTC(2) ACPI evaluation')
        self.assertGreater(before.rindex('IOLockTryLock(gPmfStatusLock)'), 0)
        self.assertIn('IOLockUnlock(gPmfStatusLock);', handler[eval_pos:])
        # No live refreshStatus() call from the sysctl read path: the bridge evaluates + commits.
        self.assertNotIn('gPmf.refreshStatus()', handler)
        self.assertIn('raw DYTC(2) status DWORD (cached; refreshed at most once per 5000 ms)',
                      TEXT)
        start = function(TEXT, 'bool PhxCPPC::start(')
        self.assertIn('gPmfStatusLock = IOLockAlloc();', start)
        self.assertIn('if (!gLock || !gPmfLock || !gPmfStatusLock || !regCall)', start)
        stop = function(TEXT, 'void PhxCPPC::stop(')
        self.assertLess(stop.index('IOLockLock(gPmfStatusLock)'), stop.index('IOLockLock(gPmfLock)'))
        self.assertLess(stop.index('gPmfVpc0->release();'), stop.index('IOLockUnlock(gPmfStatusLock)'))
        core_cpp = (SRC / 'PhxPmfCore.cpp').read_text()
        reassert = function(core_cpp, 'int Core::reassertDytc(')
        self.assertIn('dytcCall(kDytcCmdGet, &raw)', reassert)
        self.assertIn('commitStatusSuccess(raw)', reassert)
        self.assertIn('invalidateStatusCache();', reassert)
        self.assertIn('statusFetchedMs_ = nowMs();', function(core_cpp, 'void Core::commitStatusSuccess('))

    def test_pmf_dytc_reassert_oem_mode_whitelist(self):
        # Item 267: the bridge forwards only the enum value to the core whitelist; a raw DYTC word
        # is never accepted as a mode and out-of-range values return EINVAL before any ACPI call.
        handler = function(TEXT, 'static int handlePmfDytcReassert(')
        self.assertIn('if (v == 0)\n        return 0;', handler)
        self.assertIn('gPmf.reassertDytc(static_cast<uint32_t>(v))', handler)
        self.assertNotIn('kReassertDuap', handler)             # no hard-coded single mode
        self.assertNotIn('0x0012B001u', handler)               # no raw command literal in the handler
        self.assertNotIn('0x0013B001u', handler)
        self.assertNotIn('kDytcCmd', handler)                  # raw DYTC words live only in the core
        self.assertIn('gPmf.rejected()', handler)              # rejected accounting preserved
        self.assertIn('gPmf.applies()', handler)
        self.assertIn('gPmf.errors()', handler)
        self.assertIn('gPmf.disarmed()', handler)
        core_cpp = (SRC / 'PhxPmfCore.cpp').read_text()
        allowed = function(core_cpp, 'bool isAllowedReassertMode(')
        for mode in ('kReassertNoop', 'kReassertDuap', 'kReassertDupf', 'kReassertDubt'):
            self.assertIn(f'case {mode}:', allowed)
        cmds = function(core_cpp, 'uint32_t reassertCommands(')
        self.assertIn('cmds[0] = kDytcCmdClearMmcOverride;\n        cmds[1] = kDytcCmdDuap;', cmds)
        self.assertIn('cmds[0] = kDytcCmdDupf;', cmds)
        self.assertIn('cmds[0] = kDytcCmdDubt;', cmds)
        # CB-01 OEM power is the 27-byte XSMU packet via DYTC; ALIB 17-byte stays backward-compatible.
        self.assertIn('kAlibPacketBytes = 17u', (SRC / 'PhxPmfCore.h').read_text())
        self.assertIn('CB-01 OEM power is DYTC XSMU', TEXT)

    def test_info_plist_metadata(self):
        with open(SRC / 'Info.plist', 'rb') as f:
            info = plistlib.load(f)
        self.assertEqual(info['CFBundleIdentifier'], 'org.drip.PhxCPPC')
        self.assertEqual(info['CFBundleExecutable'], 'PhxCPPC')
        self.assertEqual(info['CFBundlePackageType'], 'KEXT')
        self.assertEqual(info['CFBundleVersion'], info['CFBundleShortVersionString'])
        self.assertEqual(info['CFBundleShortVersionString'], '1.0.4')
        self.assertIn('static constexpr char kPhxCppcVersion[] = "1.0.4";', TEXT)
        self.assertIn('IOLog("PhxCPPC %s:', TEXT)
        # the kernel reports the kmod version: it must agree with the bundle
        self.assertIn(f'KMOD_EXPLICIT_DECL(org.drip.PhxCPPC, "{info["CFBundleVersion"]}", _start, _stop)',
                      (SRC / 'kmod_info.c').read_text())
        personality = info['IOKitPersonalities']['PhxCPPC']
        self.assertEqual(personality['IOClass'], 'PhxCPPC')
        self.assertEqual(personality['IOProviderClass'], 'IOResources')
        self.assertEqual(personality['IOMatchCategory'], 'PhxCPPC')
        self.assertEqual(set(info['OSBundleLibraries']),
                         {'com.apple.iokit.IOACPIFamily', 'com.apple.kpi.bsd', 'com.apple.kpi.iokit',
                          'com.apple.kpi.libkern', 'com.apple.kpi.mach', 'com.apple.kpi.unsupported'})
        self.assertEqual(info['OSBundleLibraries']['com.apple.iokit.IOACPIFamily'], '1.4')
        # the only external KPI it needs beyond libkern: mp_rendezvous_no_intrs and cpu_number
        self.assertIn('void mp_rendezvous_no_intrs(void (*action)(void *), void *arg);', TEXT)
        self.assertIn('int cpu_number(void);', TEXT)
        self.assertIn('com.apple.kpi.bsd', (SRC / 'Info.plist').read_text())   # proc_selfname/proc_selfpid

    def test_request_bitfield_semantics_under_sanitizers(self):
        """writeOne() compiled from the real source against a fake MSR file."""
        body = function(TEXT, 'static void writeOne(')
        struct = TEXT[TEXT.index('struct WriteOp {'):TEXT.index('static void writeOne(')]
        # only the constants: the slice stops before the real rdmsr/wrmsr/cpuid instructions
        consts = TEXT[TEXT.index('static constexpr uint32_t kMsrCppcCap1'):TEXT.index('static inline uint64_t rdmsr')]
        harness = r'''
#include <cstdint>
#include <cstdio>
#include <cassert>
#include <cstring>
''' + consts + struct + r'''
static uint64_t msr[0x10000]; static int writes = 0;
static inline uint64_t &M(uint32_t m) { return msr[m & 0xffff]; }   // as rdmsr/wrmsr index it
static inline uint64_t rdmsr(uint32_t m) { return msr[m & 0xffff]; }
static inline void wrmsr(uint32_t m, uint64_t v) { msr[m & 0xffff] = v; writes++; }
''' + body + r'''
static uint64_t cap1_for(int c) { return (uint64_t)(200 + c) | ((uint64_t)(64 + c) << 8) | ((uint64_t)(150 + c) << 16) | ((uint64_t)(230 + c) << 24); }
int main() {
    // enable (what 1) on a CPU whose firmware left REQ at 0: seed max = highest, min = lowest nonlinear, keep EPP
    M(0xC00102B1) = 0; M(0xC00102B3) = 0x42ull << 24; M(0xC00102B0) = 0x2b | (0x40ull << 8) | (0x96ull << 16) | (0xe8ull << 24);
    WriteOp en = {1, 0, 0}; writeOne(&en);
    assert(M(0xC00102B1) == 1);
    assert(M(0xC00102B3) == (0xe8 | (0x40ull << 8) | (0x42ull << 24)));   // max=232, min=64, des=0, epp kept
    // enable again with a non-zero max: the request is left alone (no reseed), and enable is idempotent
    uint64_t before = M(0xC00102B3); int w = writes; writeOne(&en); assert(M(0xC00102B3) == before && writes == w);
    // request (what 2): epp only -> keep max/min, write epp, desired 0
    M(0xC00102B3) = 0xe8 | (0x40ull << 8) | (0x11ull << 16) | (0x42ull << 24);
    WriteOp epp = {2, (uint64_t)0x80 << 24, ~(0xffull << 24) & ~0xff0000ull, false, false};
    writeOne(&epp);
    assert(M(0xC00102B3) == (0xe8 | (0x40ull << 8) | (0x80ull << 24)));
    // explicit max/min values are written as given
    WriteOp lim = {2, 150 | ((uint64_t)70 << 8), ~0xffffull & ~0xff0000ull, false, false};
    writeOne(&lim);
    assert(M(0xC00102B3) == (150 | (70ull << 8) | (0x80ull << 24)));
    // ownMax/ownMin: each CPU's CAP1 limits, so preferred cores keep their higher ceiling
    for (int c = 0; c < 4; c++) { M(0xC00102B0) = cap1_for(c); WriteOp own = {2, 0, ~0xffffull & ~0xff0000ull, true, true}; writeOne(&own);
        assert((M(0xC00102B3) & 0xff) == 230 + c); assert(((M(0xC00102B3) >> 8) & 0xff) == 64 + c); }
    assert(M(0xC00102B3) >> 24 == 0x80);   // epp untouched by keepMask
    // boost (what 3): HWCR.CpbDis set/cleared, other bits kept
    M(0xC0010015) = 0x1000000; WriteOp boff = {3, 0, 0}; writeOne(&boff);
    assert(M(0xC0010015) == (0x1000000 | (1ull << 25)));
    WriteOp bon = {3, 1, 0}; writeOne(&bon);
    assert(M(0xC0010015) == 0x1000000);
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

    def test_dump_accumulator_is_signed_safe(self):
        dump = function(TEXT, 'static int handleDump(')
        # snprintf returns int: a negative return must not wrap the size_t offset, and IOMalloc may fail
        self.assertIn('int n = snprintf(buf + o, cap - o,', dump)
        self.assertIn('o += n > 0 ? static_cast<size_t>(n) : 0;', dump)
        self.assertIn('for (int i = 0; n > 0 && o < cap - 160 && i < kMaxCpus; i++)', dump)
        self.assertIn('if (o > cap)\n        o = cap;', dump)
        self.assertIn('if (!buf) {\n        IOLockUnlock(gLock);\n        return ENOMEM;\n    }', dump)
        self.assertNotRegex(dump, r'o \+= snprintf')


if __name__ == '__main__':
    unittest.main()
