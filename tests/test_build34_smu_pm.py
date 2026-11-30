#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""build34 opt-in --with-smu-pm: the staged SMU power-management delta is additive, lock-safe and composes.

The flag is off by default: every existing recipe stages byte-for-byte as before. With it, PhxBringup gains SMU 13.0.4
telemetry and a GFX clock policy on their own timer thread (debug.phx_pm_*). What these tests prove, offline:

  - control invariance: without the flag nothing changes, in any recipe (compared with the commit before the flag);
  - anchor drift: each anchor must match exactly once, a doubled anchor is refused, and the baseline is refused;
  - additive: PHX_KEXT_BUILD stays 34, gpuRetired() / retireQueueLocked() / vmidFree() / queueFence() / smuMessage() are
    byte-identical with and without the flag, and the userspace doDbgSmu allow-list is not widened;
  - smuLock: the PM tick sends only through smuMessage(), which holds smuLock for the whole exchange, so it is
    serialized with doDbgSmu() and with --with-vcn-power (PowerUpVcn / PowerDownVcn); it takes no other lock there;
  - rlcLock: killWaves() (hang watchdog) and cgPolicy() (PM tick) are the only users, both via rlcSafeMode(), which
    holds rlcLock from enter to exit, alone: never together with smuLock, gpuLock, umaLock or a client lock. The real
    bodies are run on two threads against lock-discipline fakes under ASan/UBSan;
  - the table page 0x1200000 is clear of all 21 VRAM regions of the build34 layout, and both pspRing() and pmSetup()
    refuse the overlap, whichever side runs second;
  - sysctls: 34 oids, each declared, registered and unregistered exactly once, in a consistent order;
  - the clock policy never sends HardMin above SoftMax and never a floor above the PMFW's own minimum.
"""
from pathlib import Path
import importlib.util
import re
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tools'))
from build34_uma_stage import stage_abi, stage_driver  # noqa: E402
from upstream34_layout import smu_pm, vcn_power  # noqa: E402

DRIVER = ROOT / 'src/phxbringup/PhxBringup.cpp'
ABI = ROOT / 'src/phxbringup/PhxNativeABI.h'
BASE_COMMIT = 'b44b785'   # the commit before --with-smu-pm existed
FULL = dict(with_vcn_power=True, with_uma_local_nc=True, with_uma_zero_clflush=True, with_bo_fence_retire=True)
RECIPES = ({}, dict(with_vcn_power=True), dict(with_uma_local_nc=True), dict(with_uma_zero_clflush=True),
           dict(with_bo_fence_retire=True), dict(with_vcn_power=True, with_bo_fence_retire=True), FULL)


def head_stage():
    """stage_driver / stage_abi as of BASE_COMMIT (loaded from git, never from the working tree)."""
    source = subprocess.run(['git', 'show', f'{BASE_COMMIT}:tools/build34_uma_stage.py'], cwd=ROOT,
                            capture_output=True, text=True, check=True).stdout
    spec = importlib.util.spec_from_loader('baseline_stage', loader=None)
    module = importlib.util.module_from_spec(spec)
    module.__file__ = str(ROOT / 'tools/build34_uma_stage.py')
    exec(compile(source, 'baseline_stage', 'exec'), module.__dict__)
    return module


def method(source: str, signature: str) -> str:
    """The function whose text starts with `signature`, through its matching closing brace."""
    start = source.index(signature)
    brace = source.index('{', start)
    depth = 0
    for i in range(brace, len(source)):
        if source[i] == '{':
            depth += 1
        elif source[i] == '}':
            depth -= 1
            if depth == 0:
                return source[start:i + 1]
    raise ValueError(signature)


def functions(source: str):
    """{name: body} for every out-of-line function of the staged driver (Class::x, and the file-static pm* helpers)."""
    found = {}
    for pattern, name_group in ((r'^(?:[A-Za-z_][\w:<>\*& ]*?[\s\*&])?(\w+)::(\w+)\([^;{]*?\)\s*(?:const\s*)?\{', 2),
                                (r'^static [^\n(]*?\b(pm\w+)\([^;{]*?\)\s*\{', 1)):
        for m in re.finditer(pattern, source, re.M):
            if m.group(name_group) not in found:
                found[m.group(name_group)] = method(source, m.group(0))
    return found


def compile_and_run(harness: str):
    """Compile a C++ harness with every warning an error and ASan+UBSan fatal, run it, and return its output."""
    with tempfile.TemporaryDirectory() as temp:
        path, binary = Path(temp) / 'test.cpp', Path(temp) / 'test'
        path.write_text(harness)
        built = subprocess.run(['clang++', '-std=c++17', '-O1', '-g', '-Wall', '-Wextra', '-fsanitize=address,undefined',
                                '-fno-sanitize-recover=all', '-pthread', str(path), '-o', str(binary)],
                               capture_output=True, text=True)
        assert built.returncode == 0, built.stderr
        result = subprocess.run([str(binary)], capture_output=True, text=True, timeout=60)
        assert result.returncode == 0, result.stderr
        assert result.stderr == '', result.stderr
        return result.stdout


class SmuPmStaging(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.driver = DRIVER.read_bytes()
        cls.abi = ABI.read_bytes()
        cls.baseline = head_stage()

    def staged(self, smu_pm_on=True, **kwargs):
        return stage_driver(self.driver, with_smu_pm=smu_pm_on, **kwargs).decode('utf-8')

    def test_control_invariance_without_the_flag(self):
        for kwargs in RECIPES:
            with self.subTest(kwargs=kwargs):
                self.assertEqual(stage_driver(self.driver, **kwargs), self.baseline.stage_driver(self.driver, **kwargs))
                self.assertEqual(stage_abi(self.abi, kwargs.get('with_vcn_power', False)),
                                 self.baseline.stage_abi(self.abi, kwargs.get('with_vcn_power', False)))
        # the flag is off unless asked, and a false flag is the same as no flag
        self.assertEqual(stage_driver(self.driver, with_smu_pm=False, **FULL), self.baseline.stage_driver(self.driver, **FULL))
        self.assertEqual(stage_abi(self.abi, with_vcn_power=True, with_smu_pm=False),
                         self.baseline.stage_abi(self.abi, with_vcn_power=True))

    def test_the_flag_changes_only_what_it_adds(self):
        for kwargs in ({}, FULL):
            plain, patched = self.staged(False, **kwargs), self.staged(True, **kwargs)
            self.assertNotEqual(plain, patched)
            # every marker of the other flags is still there exactly as often
            for marker in ('*pte = leaf & ~(7ull << 48);', 'ringPut(q, k++, 0x06603514);', 'clflush (%0)',
                           'case PHX_PPSMC_PowerUpVcn:', 'reapZombies(false);', 'owner->telemetryClientOpen(clientPid',
                           'retireQueueLocked(q);', 'zeroUmaRange(out.physBase, out.bytes)'):
                self.assertEqual(patched.count(marker), plain.count(marker), marker)
            # only five lines of the staged driver disappear, each one extended or re-indented by a rewrite (same
            # set whatever else was composed: killWaves' safe-mode bracket and the pspRing limit)
            removed = sorted(set(plain.splitlines()) - set(patched.splitlines()))
            self.assertEqual(removed, sorted([
                '    wreg(kRegRlcSafeMode, 0x3);                        // CMD | MESSAGE 1: enter',
                '    for (int i = 0; i < 1000 && (rreg(kRegRlcSafeMode) & 1); i++)',
                '    wreg(kRegRlcSafeMode, 0x1);                        // CMD, MESSAGE 0: exit',
                '                   PHX_VRAM_FWBUF_OFF + PHX_VRAM_FWBUF_SIZE > fbAperLen) {',
                '            r = kIOReturnBadArgument;        // ring+cmd+fence must sit below the TMR; fw_buf must fit the aperture',
            ]))

    def test_additive_identity_and_untouched_retirement(self):
        for kwargs in ({}, dict(with_bo_fence_retire=True), dict(with_vcn_power=True), FULL):
            with self.subTest(kwargs=kwargs):
                plain, patched = self.staged(False, **kwargs), self.staged(True, **kwargs)
                self.assertEqual(patched.count('#define PHX_KEXT_BUILD 34u\n'), 1)
                self.assertEqual(patched.count('#define PHX_KEXT_BUILD'), 1)
                self.assertIn('setProperty("phx-stage", "E3");', patched)
                a, b = functions(plain), functions(patched)
                # only killWaves (same register sequence, through rlcLock) and the four lifecycle/sysctl sites are
                # rewritten; everything else, the lock-free fence reader and the queue retirement included, is intact
                self.assertEqual(sorted(n for n in a if b[n] != a[n]), ['killWaves', 'newUserClient', 'pspRing', 'setPowerState', 'start', 'stop'])
                self.assertEqual(sorted(set(b) - set(a)),
                                 ['cgPolicy', 'pmPolicy', 'pmSend', 'pmSetRange', 'pmSetup', 'pmStep', 'pmTablePageOwned',
                                  'pmTick', 'pmTransfer', 'rlcSafeMode'])
                always = ('gpuRetired', 'retireQueueLocked', 'vmidFree', 'queueFence', 'smuMessage', 'smuPoll', 'hangCheck',
                          'gpuSubmit', 'vmUnmap', 'vmMap', 'vmMapUma', 'doBoFree', 'doBoCreate', 'doBoImportHost', 'freeAll',
                          'clientClose', 'umaFree', 'umaAlloc', 'doSubmit', 'hangTick', 'doGemVa', 'doDbgSmu',
                          'telemetryClientOpen', 'clearRing', 'loadIpFw', 'pspSubmit', 'pspRunCmd')
                # the BO fence-retire module's own functions exist only when that flag is on
                bo_fence = ('reapZombies', 'deferZombie', 'boRelease', 'gpuBusy')
                for name in always + (bo_fence if kwargs.get('with_bo_fence_retire') else ()):
                    self.assertIn(name, a, name)
                    self.assertEqual(b[name], a[name], f'{name} changed under --with-smu-pm')
                self.assertEqual(set(a) - set(b), set())
                # the reader the fork keeps: the exact lock-free loop, reading the fences
                self.assertEqual(patched.count('uint64_t gpuRetired() const;'), 1)
                self.assertEqual(patched.count('uint64_t PhxBringup::gpuRetired() const {'), 1)
                # killWaves: same SQ_CMD word, now inside the RLC safe-mode bracket
                self.assertIn('wreg(kRegSqCmd, 0x13u | (all ? 0u : (0x80u | (vmid & 0xfu) << 28)));', b['killWaves'])
                self.assertEqual(re.findall(r'IOLock(?:Lock|Unlock)\(\w+\)', b['killWaves']), [])

    def test_userspace_smu_allow_list_is_not_widened(self):
        # PM talks to smuMessage() itself; the debug selector userspace can call keeps its exact allow-list
        for vcn in (False, True):
            plain = self.staged(False, with_vcn_power=vcn)
            patched = self.staged(True, with_vcn_power=vcn)
            allow = method(plain, 'IOReturn IOAccelPhxNativeClient::doDbgSmu(')
            self.assertEqual(method(patched, 'IOReturn IOAccelPhxNativeClient::doDbgSmu('), allow)
            self.assertEqual(allow.count('case PHX_PPSMC_PowerUpVcn:'), 1 if vcn else 0)
            for msg in ('SetDriverDramAddrHigh', 'SetDriverDramAddrLow', 'TransferTableSmu2Dram'):
                self.assertNotIn(msg, allow)
        # the kernel side is the only sender of the table messages
        patched = self.staged(True, with_vcn_power=True)
        for msg in ('PHX_PPSMC_SetDriverDramAddrHigh', 'PHX_PPSMC_SetDriverDramAddrLow', 'PHX_PPSMC_TransferTableSmu2Dram'):
            self.assertEqual(len(re.findall(r'pmSend\(' + msg + r'\b', patched)), 1, msg)
            self.assertEqual(len(re.findall(r'(?<!pmSend\()\b' + msg + r'\b', patched)), 0, msg)   # nowhere else

    def test_anchor_drift_is_refused(self):
        staged = self.staged(False)
        with self.assertRaisesRegex(ValueError, 'anchor drift'):
            smu_pm.candidate_driver('not the staged driver')
        for old, new in smu_pm.REPLACEMENTS:
            with self.subTest(anchor=old[:56]):
                self.assertEqual(staged.count(old), 1)
                self.assertIn(new, smu_pm.candidate_driver(staged).decode())
                with self.assertRaisesRegex(ValueError, 'anchor drift'):
                    smu_pm.candidate_driver(staged.replace(old, old + old, 1))
                with self.assertRaisesRegex(ValueError, 'anchor drift'):
                    smu_pm.candidate_driver(staged.replace(old, '', 1))
        # the insert keeps its own anchor, so the module applied twice is refused too
        with self.assertRaisesRegex(ValueError, 'anchor drift'):
            smu_pm.candidate_driver(smu_pm.candidate_driver(staged))
        # the raw baseline (not the staged text) is refused: its anchors were moved by the staging
        with self.assertRaisesRegex(ValueError, 'anchor drift'):
            smu_pm.candidate_driver(self.driver)
        with self.assertRaisesRegex(ValueError, 'SHA-256 mismatch'):
            stage_driver(b'x', with_smu_pm=True)
        with self.assertRaisesRegex(ValueError, 'anchor drift'):
            smu_pm.candidate_abi(b'#define nothing\n')
        # the ABI insert repeats its own anchor, so a header that already carries the block is refused outright
        once = stage_abi(self.abi, with_smu_pm=True)
        self.assertEqual(once.count(smu_pm.ABI_ANCHOR.encode()), 1)
        self.assertEqual(once.count(b'#define PHX_VRAM_SMU_TABLE_OFF'), 1)
        for staged in (once, stage_abi(self.abi, with_vcn_power=True, with_smu_pm=True)):
            with self.assertRaisesRegex(ValueError, 'anchor drift'):
                smu_pm.candidate_abi(staged)
        # every ABI drift is refused rather than guessed
        text = self.abi.decode()
        for broken in (text.replace(smu_pm.ABI_ANCHOR, ''), text.replace(smu_pm.ABI_ANCHOR, smu_pm.ABI_ANCHOR * 2)):
            with self.assertRaisesRegex(ValueError, 'anchor drift'):
                smu_pm.candidate_abi(broken.encode())

    def test_every_anchor_still_matches_once_whatever_was_composed(self):
        # order independence with --with-bo-fence-retire: both append inside the same sysctl blocks
        for kwargs in RECIPES:
            with self.subTest(kwargs=kwargs):
                patched = self.staged(True, **kwargs)
                self.assertEqual(patched.count('for (struct sysctl_oid *o : kPmOids)'), 2)
                for name in ('phx_vram_used_bytes', 'phx_bo_deferred'):
                    self.assertEqual(patched.count(f'sysctl_register_oid(&sysctl__debug_{name});'),
                                     patched.count(f'sysctl_unregister_oid(&sysctl__debug_{name});'))
        # stage_driver applies the module after bo-fence-retire: the bo-fence module still matches its own anchors after
        both = self.staged(True, with_bo_fence_retire=True)
        self.assertLess(both.index('sysctl_register_oid(&sysctl__debug_phx_bo_close_busy);'),
                        both.index('sysctl_register_oid(o);'))
        self.assertLess(both.index('sysctl_unregister_oid(&sysctl__debug_phx_bo_close_busy);'),
                        both.index('sysctl_unregister_oid(o);'))

    def test_abi_is_staged_not_edited(self):
        self.assertNotIn(b'PHX_VRAM_SMU_TABLE_OFF', self.abi)
        self.assertNotIn(b'phx_smu13_0_4_metrics', self.abi)
        for vcn, smu in ((False, False), (True, False), (False, True), (True, True)):
            out = stage_abi(self.abi, with_vcn_power=vcn, with_smu_pm=smu).decode()
            self.assertEqual('PHX_PPSMC_PowerUpVcn' in out, vcn)
            self.assertEqual('PHX_VRAM_SMU_TABLE_OFF' in out, smu)
            self.assertEqual(out.count('#define PHX_VRAM_SMU_TABLE_OFF 0x1200000ull'), int(smu))
        both = stage_abi(self.abi, with_vcn_power=True, with_smu_pm=True).decode()
        # both inserts sit in the same message-id block and are each present once, in id order
        self.assertLess(both.index('#define PHX_PPSMC_PowerDownVcn'), both.index('#define PHX_PPSMC_SetDriverDramAddrHigh'))
        self.assertLess(both.index('#define PHX_PPSMC_SetHardMinFclkByFreq'), both.index('#define PHX_PPSMC_Result_OK'))
        self.assertEqual(both.count('#define PHX_PPSMC_SetHardMinFclkByFreq 0x23u'), 1)
        for d in ('PHX_PPSMC_SetDriverDramAddrHigh 0x0Du', 'PHX_PPSMC_SetDriverDramAddrLow  0x0Eu',
                  'PHX_PPSMC_TransferTableSmu2Dram 0x0Fu', 'PHX_PPSMC_Result_OK             0x01u',
                  'PHX_SMU13_0_4_DRIVER_IF_VERSION 8u', 'PHX_SMU_TABLE_DPMCLOCKS   4u', 'PHX_SMU_TABLE_SMU_METRICS 7u',
                  'PHX_SMU_DPMCLOCKS_SIZE        304u', 'PHX_SMU_DPMCLOCKS_MINGFX_OFF  296u'):
            self.assertEqual(both.count(d), 1, d)

    def test_metrics_struct_layout_is_pinned_by_static_asserts(self):
        abi = smu_pm.candidate_abi(self.abi).decode()
        start = abi.index('struct phx_smu13_0_4_metrics {')
        struct = abi[start:abi.index('};', start)]
        # SmuMetrics_t of smu13_driver_if_v13_0_4.h, counted independently of the static_asserts below: 16 declarations,
        # 46 named members (43 of them u16, seven of those arrays: 2, 2, 2, 8, 8, 8 and 8 wide)
        declarations = re.findall(r'uint(16|32)_t ([^;]+);', struct)
        self.assertEqual(len(declarations), 16)
        members = [x.strip() for kind, names in declarations for x in names.split(',')]
        self.assertEqual(len(members), 46)
        self.assertEqual(len(set(members)), 46)                       # no name twice
        self.assertEqual(len(re.findall(r'\w+\[\d+\]', struct)), 7)
        # 39 scalar u16 + (2+2+2+8+8+8+8) = 38 array u16 = 77 u16 = 154 bytes, padded to 156 before the u32 counter
        arrays = [int(n) for n in re.findall(r'\w+\[(\d+)\]', struct)]
        self.assertEqual(arrays, [2, 2, 2, 8, 8, 8, 8])
        u16 = sum(1 for kind, names in declarations if kind == '16' for _ in names.split(','))
        u32 = sum(1 for kind, names in declarations if kind == '32' for _ in names.split(','))
        self.assertEqual((u16, u32), (43, 3))
        self.assertEqual(160 - 4, (u16 - len(arrays) + sum(arrays)) * 2 + 2 * 4)
        for array in ('Voltage[2]', 'Current[2]', 'Power[2]', 'CoreFrequency[8]', 'CorePower[8]', 'CoreTemperature[8]',
                      'AverageCoreC0Residency[8]'):
            self.assertEqual(struct.count(array), 1, array)
        # no packing: the offsets are the header's own natural layout, which the compile below confirms
        self.assertNotIn('#pragma pack', struct)
        self.assertNotIn('__attribute__((packed))', struct)
        for rule in ('sizeof(phx_smu13_0_4_metrics) == 160', 'MetricsCounter) == 156', 'ApuPower) == 92', 'AverageGfxclkFrequency) == 120'):
            self.assertEqual(abi.count(rule), 1, rule)
        # the header is C++ (the baseline's own static_asserts are unguarded); its layout really is the pinned one
        self.assertIn('#ifdef __cplusplus', abi)
        with tempfile.TemporaryDirectory() as temp:
            # compilable both as C and as C++ with every warning an error: the offsets the asserts pin are the layout
            for compiler, std, name in (('clang++', '-std=c++17', 'abi.cpp'),):
                path, obj = Path(temp) / name, Path(temp) / (name + '.o')
                path.write_text('#include <stdint.h>\n#include <stddef.h>\n' + abi)
                built = subprocess.run([compiler, std, '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined',
                                        '-I', str(ROOT / 'src/phxbringup'), str(path), '-c', '-o', str(obj)],
                                       capture_output=True, text=True)
                self.assertEqual(built.returncode, 0, built.stderr)

    def test_sysctls_registered_and_unregistered_once(self):
        patched = self.staged(True, **FULL)
        oids = re.search(r'static struct sysctl_oid \*const kPmOids\[\] = \{(.*?)\};', patched, re.S).group(1)
        names = re.findall(r'&sysctl__debug_(phx_pm_\w+)', oids)
        self.assertEqual(len(names), 34)
        self.assertEqual(len(set(names)), 34)
        # seven writable tunables declared by SYSCTL_INT, 27 read-only values through the PHX_PM_RO macro: the list
        # names every declared oid, and only those
        writable = set(re.findall(r'OID_AUTO, (phx_pm_\w+),', patched))
        readonly = set(re.findall(r'^PHX_PM_RO\((phx_pm_\w+),', patched, re.M))
        self.assertEqual((len(writable), len(readonly)), (7, 27))
        self.assertEqual(writable | readonly, set(names))
        self.assertEqual(writable & readonly, set())
        for name in names:
            # declared exactly once (the SYSCTL_INT / PHX_PM_RO call names it) and listed exactly once. The name is
            # matched whole: phx_pm_up is a prefix of phx_pm_updates
            self.assertEqual(len(re.findall(r'(?:OID_AUTO, |PHX_PM_RO\()' + name + r',', patched)), 1, name)
            self.assertEqual(len(re.findall(r'&sysctl__debug_' + name + r'\b(?!\w)', patched)), 1, name)
        # every read-only value is a field of gPm that the PM code assigns somewhere (pmSetup, pmSetRange, pmStep)
        pm_code = patched[patched.index('// ---- power management (SMU 13.0.4)'):patched.index('bool PhxBringup::claimSession()')]
        fields = re.findall(r'^PHX_PM_RO\(\w+, (\w+),', patched, re.M)
        self.assertEqual(len(fields), 27)
        for field in fields:
            self.assertRegex(pm_code, r'gPm\.' + field + r'(\+\+| = )', field)   # assigned, or counted up
        # the writable tunables are the seven plain ints, each bound by address in its SYSCTL_INT call
        for var in ('gPmMs', 'gPmMode', 'gPmGfxMax', 'gPmUp', 'gPmTarget', 'gPmStepDown', 'gPmCg'):
            self.assertEqual(patched.count('CTLFLAG_RW | CTLFLAG_LOCKED, &' + var + ','), 1, var)
        self.assertEqual(patched.count('for (struct sysctl_oid *o : kPmOids)\n            sysctl_register_oid(o);'), 1)
        self.assertEqual(patched.count('for (struct sysctl_oid *o : kPmOids)\n            sysctl_unregister_oid(o);'), 1)
        # registered with the first user client, like every other sysctl here; unregistered in stop()
        new_user = method(patched, 'IOReturn PhxBringup::newUserClient(')
        self.assertIn('if (!gSysctlUp && OSCompareAndSwap(0, 1, &gSysctlUp)) {', new_user)
        stop = method(patched, 'void PhxBringup::stop(')
        self.assertLess(stop.index('sysctl_unregister_oid(o);'), stop.index('gSysctlUp = 0;'))
        # nothing is on until asked
        for default in ('static int gPmMs = 250;', 'static int gPmMode = 0;', 'static int gPmGfxMax = 0;',
                        'static int gPmCg = 0;', 'static int gPmUp = 70;', 'static int gPmTarget = 50;',
                        'static int gPmStepDown = 300;'):
            self.assertEqual(patched.count(default), 1, default)
        self.assertNotIn('PE_parse_boot_argn("phx_pm', patched)   # no boot-arg turns anything on either

    def test_timer_lifetime_in_start_and_stop(self):
        patched = self.staged(True, **FULL)
        start = method(patched, 'bool PhxBringup::start(')
        self.assertIn('pmCall = thread_call_allocate(pmTick, this);', start)
        self.assertLess(start.index('rlcLock = IOLockAlloc();'), start.index('pmCall = thread_call_allocate('))
        self.assertLess(start.index('pmCall = thread_call_allocate('), start.index('registerService();'))
        stop = method(patched, 'void PhxBringup::stop(')
        # the watchdog is stopped first (as before), then the PM timer: stopped and freed before anything it uses is
        # released, its last act handing the PMFW its range back while smuLock and mmio are still ours
        order = ['thread_call_cancel_wait(hangCall);', 'pmStop = true;', 'thread_call_cancel_wait(pmCall);',
                 'thread_call_free(pmCall);', 'pmSetRange(gPm.dpmMin, gPm.dpmMax);', 'sysctl_unregister_oid(o);',
                 'IOLockFree(umaLock);', 'clearRing();', 'IOLockFree(gpuLock);', 'IOLockFree(rlcLock);',
                 'IOLockFree(smuLock);']
        positions = [stop.index(s) for s in order]
        self.assertEqual(positions, sorted(positions))
        # the tick does not re-arm once stopped or dead, and skips while asleep
        tick = method(patched, 'void PhxBringup::pmTick(')
        self.assertLess(tick.index('if (me->pmStop || me->pmDead)'), tick.index('thread_call_enter_delayed(me->pmCall'))
        self.assertIn('if (ms > 0 && !me->isSleeping)', tick)
        self.assertEqual(tick.count('thread_call_enter_delayed('), 1)
        wake = method(patched, 'IOReturn PhxBringup::setPowerState(')
        self.assertIn('pmResync = true;', wake)   # the SMU may have lost the driver table address
        self.assertLess(wake.index('pmResync = true;'), wake.index('isSleeping = false;'))
        self.assertIn('if (pmResync) {', method(patched, 'void PhxBringup::pmStep('))

    def test_smu_messages_are_serialized_by_smu_lock_only(self):
        """The PM call tree takes smuLock (inside smuMessage) and nothing else; rlcLock is taken alone."""
        patched = self.staged(True, **FULL)
        funcs = functions(patched)
        lock = r'IOLock(?:Lock|Unlock)\((\w+)\)'
        for name in ('pmSend', 'pmTransfer', 'pmSetup', 'pmSetRange', 'pmPolicy', 'pmTablePageOwned'):
            self.assertEqual(re.findall(lock, funcs[name]), [], name)            # no lock of its own
        self.assertEqual(set(re.findall(lock, funcs['smuMessage'])), {'smuLock'})  # the one it goes through
        self.assertEqual(set(re.findall(lock, funcs['rlcSafeMode'])), {'rlcLock'})
        # every message the PM code sends goes through pmSend() or smuMessage(); no register pokes of the mailbox
        pm_code = ''.join(funcs[n] for n in ('pmSend', 'pmTransfer', 'pmSetup', 'pmSetRange', 'pmPolicy', 'pmStep'))
        self.assertNotRegex(pm_code, r'\bwreg\(|\brreg\(')
        self.assertEqual(pm_code.count('smuMessage('), 2)   # pmSend, and the DriverIf probe in pmSetup
        for call in re.findall(r'pmSend\((\w+),', pm_code):
            self.assertTrue(call.startswith('PHX_PPSMC_'), call)
        # smuLock is taken for the whole exchange (pre-poll, both registers, the response), unchanged
        self.assertIn('IOLockLock(smuLock);\n    // The first message of the boot skips the pre-poll', funcs['smuMessage'])
        # rlcLock: only rlcSafeMode takes it, and only killWaves and cgPolicy call rlcSafeMode
        takers = [n for n, b in funcs.items() if re.search(r'IOLockLock\(rlcLock\)', b)]
        self.assertEqual(takers, ['rlcSafeMode'])
        callers = sorted(n for n, b in funcs.items() if n != 'rlcSafeMode' and re.search(r'\brlcSafeMode\(', b))
        self.assertEqual(callers, ['cgPolicy', 'killWaves'])
        # neither caller holds another lock while it does
        for n in callers:
            self.assertEqual(re.findall(lock, funcs[n]), [], n)
        # hangCheck releases gpuLock before killWaves(); cgPolicy is called from pmStep with nothing held
        hang = funcs['hangCheck']
        self.assertLess(hang.rindex('IOLockUnlock(gpuLock);'), hang.index('killWaves('))
        self.assertEqual(re.findall(lock, funcs['pmStep']), [])
        self.assertEqual(re.findall(lock, funcs['pmTick']), [])
        # so no path holds rlcLock together with smuLock, gpuLock, umaLock or a client lock: no order to invert
        self.assertNotIn('rlcLock', funcs['smuMessage'] + funcs['gpuSubmit'] + funcs['vmMap'] + funcs['vmMapUma'] +
                         funcs['umaFree'] + funcs['umaAlloc'] + funcs['doDbgSmu'])

    def test_kill_waves_keeps_its_register_sequence(self):
        patched = self.staged(True, **FULL)
        kill = method(patched, 'void PhxBringup::killWaves(')
        safe = method(patched, 'void PhxBringup::rlcSafeMode(')
        # enter, wait for the message to be taken, SQ_CMD kill (broadcast or one VMID), exit: as before
        self.assertIn('IOLockLock(rlcLock);\n        wreg(kRegRlcSafeMode, 0x3);', safe)
        self.assertIn('for (int i = 0; i < 1000 && (rreg(kRegRlcSafeMode) & 1); i++)\n            IODelay(1);', safe)
        self.assertIn('wreg(kRegRlcSafeMode, 0x1);                    // CMD, MESSAGE 0: exit\n        if (rlcLock)\n            IOLockUnlock(rlcLock);', safe)
        self.assertEqual(kill.count('rlcSafeMode(true);'), 1)
        self.assertLess(kill.index('rlcSafeMode(true);'), kill.index('wreg(kRegSqCmd,'))
        self.assertIn('wreg(kRegSqCmd, 0x13u | (all ? 0u : (0x80u | (vmid & 0xfu) << 28)));', kill)
        self.assertLess(kill.index('wreg(kRegSqCmd,'), kill.index('rlcSafeMode(false);'))
        self.assertEqual(kill.count('OSIncrementAtomic(&gHangKills);'), 1)
        self.assertEqual(re.findall(r'IOLock(?:Lock|Unlock)\(\w+\)', kill), [])   # the lock lives in rlcSafeMode

    def test_table_page_is_clear_of_every_build34_vram_region(self):
        regions = smu_pm.BUILD34_VRAM_REGIONS
        self.assertEqual(len(regions), 20)
        page, end = smu_pm.PHX_VRAM_SMU_TABLE_OFF, smu_pm.PHX_VRAM_SMU_TABLE_OFF + smu_pm.TABLE_PAGE_BYTES - 1
        self.assertEqual((page, end), (0x1200000, 0x1200FFF))
        self.assertTrue(smu_pm.tablePageClear())
        # the regions are disjoint, well-formed, and none touches the page
        for i, (first, last, what) in enumerate(regions):
            with self.subTest(region=what):
                self.assertLessEqual(first, last)
                self.assertFalse(smu_pm.overlaps(page, end, first, last), what)
                for other_first, other_last, other_what in regions[i + 1:]:
                    self.assertFalse(smu_pm.overlaps(first, last, other_first, other_last), f'{what} overlaps {other_what}')
        # nearest neighbours on either side of the page
        below = max(regions, key=lambda r: r[1] if r[1] < page else -1)
        above = min((r for r in regions if r[0] > end), key=lambda r: r[0])
        self.assertEqual((below[1], above[0]), (0x110D3FF, 0x1400000))
        self.assertEqual(page - below[1] - 1, 0x1200000 - 0x110D3FF - 1)
        self.assertGreaterEqual(page - below[1] - 1, 0x20000)          # at least 128 KiB clear below the page
        self.assertEqual(above[0] - end - 1, 0x1FF000)
        self.assertLess(end, smu_pm.BAR0_BYTES)                          # inside BAR0, where the page is mapped
        # the numbers are the sources of truth's own, so a moved region fails here rather than silently in the table
        mesboot = (ROOT / 'tools/phxctl/mesboot.c').read_text()
        defines = dict(re.findall(r'^#define (\w+)\s+0x([0-9A-Fa-f]+)ull\b', mesboot, re.M))
        offsets = {name: int(value, 16) for name, value in defines.items()}
        for name in ('GART_PT', 'KIQ_RING', 'KIQ_WB', 'KIQ_MQD', 'KIQ_EOP', 'SCH_RING', 'SCH_WB', 'SCH_MQD', 'SCH_EOP',
                     'TESTBUF', 'MEC_RING', 'MEC_WB', 'MEC_MQD', 'MEC_EOP', 'CMP_RING', 'CMP_WB', 'CMP_MQD', 'CMP_EOP',
                     'GFX_RING', 'GFX_WB', 'GFX_MQD', 'GFX_CSB'):
            self.assertIn(name, offsets, name)
        self.assertEqual([offsets[n] for n in ('KIQ_RING', 'KIQ_WB', 'KIQ_MQD', 'KIQ_EOP')], [0x2500000, 0x2501000, 0x2502000, 0x2503000])
        self.assertEqual([offsets[n] for n in ('SCH_RING', 'SCH_WB', 'SCH_MQD', 'SCH_EOP')], [0x2510000, 0x2511000, 0x2512000, 0x2513000])
        self.assertEqual([offsets[n] for n in ('MEC_RING', 'MEC_WB', 'MEC_MQD', 'MEC_EOP')], [0x2530000, 0x2531000, 0x2532000, 0x2533000])
        self.assertEqual([offsets[n] for n in ('CMP_RING', 'CMP_WB', 'CMP_MQD', 'CMP_EOP')], [0x2540000, 0x2541000, 0x2542000, 0x2543000])
        self.assertEqual([offsets[n] for n in ('GFX_RING', 'GFX_WB', 'GFX_MQD', 'GFX_CSB')], [0x2570000, 0x2574000, 0x2575000, 0x2576000])
        self.assertEqual((offsets['GART_PT'], offsets['TESTBUF']), (0x2400000, 0x2520000))
        gart_n = int(re.search(r'^#define GART_N\s+(\d+)', mesboot, re.M).group(1))
        gfx_rdw = int(re.search(r'^#define GFX_RDW\s+(\d+)u', mesboot, re.M).group(1))
        self.assertEqual((gart_n, gfx_rdw), (32768, 2048))
        # the adopted queues' fences, as adoptQueue's in[5] names them
        self.assertIn('uint64_t in[6] = {CMP_RING, 1024, CMP_WB, 6 * 4, 8, 0x2550000};', mesboot)
        self.assertIn('uint64_t in[6] = {GFX_RING, GFX_RDW, GFX_WB, GFX_DB * 4, w, 0x2580000 | 1};', mesboot)
        abi_text = ABI.read_text()
        # (byte offsets are ull; the two PSP offsets relative to the ring are u)
        for name, value, suffix in (('PHX_VRAM_TMR_OFF', 0x1400000, 'ull'), ('PHX_VRAM_TMR_CAP', 0x1000000, 'ull'),
                                    ('PHX_VRAM_FWBUF_OFF', 0x4000000, 'ull'), ('PHX_VRAM_FWBUF_SIZE', 0x1000000, 'ull'),
                                    ('PHX_PSP_CMD_REL', 0x4000, 'u'), ('PHX_PSP_FENCE_REL', 0x8000, 'u')):
            self.assertRegex(abi_text, ('#define ' + name + r'\s+0x%X' + suffix + r'\b') % value, name)
        self.assertIn('P psp create 0x1100000 >/dev/null', (ROOT / 'tools/phxctl/bringup5.sh').read_text())
        # the ring region is the whole of what pspRing() lays out at carveOffset: ring (16 KiB) + cmd + fence page
        ring = next(r for r in regions if r[0] == 0x1100000)
        self.assertEqual(ring[1], 0x1100000 + 0x4000 + 0x400 + 0x8000 + 0x1000 - 1)
        decode = (ROOT / 'tools/phxctl/vcndecode.cpp').read_text()
        for text in ('constexpr uint64_t kVcnWindowsOffset = 0x0C400000ull;', 'constexpr uint64_t kDefaultArenaOffset = 0x0C500000ull;',
                     'constexpr uint64_t kDefaultArenaBytes = 32ull << 20;', 'BAR0 [0x0C400000, 0x0C4A2000)'):
            self.assertEqual(decode.count(text), 1, text)
        pool = (ROOT / 'src/phxbringup/PhxUmaPool.h').read_text()
        self.assertIn('static constexpr uint64_t kExpectedBar0Bytes = 256ull << 20;', pool)
        self.assertIn('static constexpr uint64_t kPilotWindowBytes = 64ull << 20;', pool)
        self.assertEqual(smu_pm.BAR0_BYTES, 0x10000000)
        # the audit catches what it is for: a region on the page, a ring grown into it, a pool that starts too low
        self.assertFalse(smu_pm.tablePageClear(regions + ((page - 0x800, page + 0x800, 'a region straddling the page'),)))
        self.assertFalse(smu_pm.tablePageClear(regions + ((0x1100000, 0x1400000 - 1, 'a ring grown to the TMR'),)))
        self.assertFalse(smu_pm.tablePageClear(regions + ((end, end, 'one byte on the last byte of the page'),)))
        self.assertFalse(smu_pm.tablePageClear(regions + ((page, page, 'one byte on the first byte of the page'),)))
        self.assertFalse(smu_pm.tablePageClear(regions + ((0x11FF000, 0x11FF000 + 0xD400 - 1, 'bringup5 ring moved up one page'),)))
        self.assertFalse(smu_pm.tablePageClear(umaPoolBase=end))        # the pool would own the page
        self.assertFalse(smu_pm.tablePageClear(umaPoolBase=page + 1))
        self.assertTrue(smu_pm.tablePageClear(umaPoolBase=end + 1))     # pool right above the page: still clear
        self.assertTrue(smu_pm.tablePageClear(()))                      # no listed region at all
        self.assertFalse(smu_pm.tablePageClear((), umaPoolBase=end))
        self.assertTrue(smu_pm.overlaps(5, 9, 9, 20) and smu_pm.overlaps(5, 9, 0, 5) and smu_pm.overlaps(5, 9, 6, 7))
        self.assertFalse(smu_pm.overlaps(5, 9, 10, 20) or smu_pm.overlaps(5, 9, 0, 4))

    def test_both_sides_refuse_a_ring_over_the_table_page(self):
        patched = self.staged(True, with_vcn_power=True)
        guard = ('                   (carveOffset <= PHX_VRAM_SMU_TABLE_OFF &&\n'
                 '                    PHX_VRAM_SMU_TABLE_OFF < carveOffset + PHX_PSP_FENCE_REL + 0x1000)) {\n'
                 '            // ring+cmd+fence must sit below the TMR and clear of the SMU table page; fw_buf must fit the aperture\n'
                 '            r = kIOReturnBadArgument;\n')
        self.assertEqual(patched.count(guard), 1)
        # the pre-existing limits stay in front of it in the same condition (not replaced by it)
        psp = method(patched, 'IOReturn PhxBringup::pspRing(')
        self.assertIn('carveOffset + PHX_PSP_FENCE_REL + 0x1000 > PHX_VRAM_TMR_OFF ||', psp)
        self.assertIn('PHX_VRAM_FWBUF_OFF + PHX_VRAM_FWBUF_SIZE > fbAperLen ||', psp)
        self.assertEqual(psp.count('r = kIOReturnBadArgument;'), psp.count('r = kIOReturnBadArgument'))
        # and the PM side: checked before the page is first written
        setup = method(patched, 'bool PhxBringup::pmSetup()')
        self.assertLess(setup.index('pmTablePageOwned(ringOff)'), setup.index('page[i] = 0;'))
        self.assertLess(setup.index('pmTablePageOwned(ringOff)'), setup.index('pmSend(PHX_PPSMC_SetDriverDramAddrHigh'))
        owned = method(patched, 'static bool pmTablePageOwned(')
        self.assertIn('if (!ringOff)\n        return false;', owned)
        self.assertIn('const uint64_t ringEnd = ringOff + PHX_PSP_FENCE_REL + 0x1000 - 1;', owned)
        self.assertIn('return page <= ringEnd && ringOff <= pageEnd;', owned)

    def test_pm_setup_refuses_unsupported_devices_and_windows(self):
        setup = self.staged(True)
        setup = method(setup, 'bool PhxBringup::pmSetup()')
        self.assertIn('if (pciDeviceId != 0x15bf && pciDeviceId != 0x15c8 && pciDeviceId != 0x1900) {', setup)
        self.assertIn('gPm.state = -1;\n        pmDead = true;\n        return false;', setup)
        self.assertIn('if (!mmio || !fbAper || !fbMcBase || PHX_VRAM_SMU_TABLE_OFF + 4096 > fbAperLen) {\n'
                      '        gPm.state = -2;', setup)
        self.assertIn('after != PHX_SMU13_0_4_DRIVER_IF_VERSION', setup)
        self.assertIn('if (lo >= 100 && hi <= 4000 && lo < hi) {', setup)   # DpmClocks_t sane before it is used
        self.assertIn('pmReady = true;\n    pmFails = 0;\n    gPm.state = 1;', setup)
        self.assertEqual(method(self.staged(True), 'bool PhxBringup::start(').count('pciDeviceId = d;'), 1)


class RealBodiesUnderSanitizers(unittest.TestCase):
    """The real rlcSafeMode / cgPolicy / killWaves / pmTablePageOwned / pmSetRange bodies, on fakes, under ASan+UBSan.

    The locks are fakes that fail the test the moment a second lock is taken while one is held, so any path that would
    hold rlcLock together with smuLock, gpuLock or umaLock is reported, not reasoned about."""

    @classmethod
    def setUpClass(cls):
        cls.patched = stage_driver(DRIVER.read_bytes(), with_smu_pm=True, **FULL).decode()

    def harness(self):
        funcs = functions(self.patched)
        # the clock-gating register table is sliced out of the staged source (three constexpr lines), not retyped
        start = self.patched.index('static constexpr uint32_t kCgRegs[6]')
        table = self.patched[start:self.patched.index('\n', self.patched.index('kCgCgcgCglsCtrlOn =', start)) + 1]
        self.assertEqual(table.count('static constexpr'), 3)
        return funcs, table

    def build_harness(self, replace=()):
        """(prologue + real bodies + main), with `replace` applied to the real bodies: (old, new) text pairs."""
        funcs, table = self.harness()
        for name in ('rlcSafeMode', 'cgPolicy', 'killWaves', 'pmTablePageOwned', 'pmSetRange'):
            self.assertIn(name, funcs, name)
        prologue = r"""
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cassert>
#include <thread>
#include <atomic>
#include <vector>
#include <algorithm>
#include <cstdarg>
#include <mutex>
#include <pthread.h>
#include <string>
// ---- lock discipline: real mutexes, so a second taker really blocks; nesting is counted, never silently allowed ----
// held[] is atomic: the two-thread section below reads it from both threads.
static std::atomic<int> held[4];
// nestedFirst names the first violation, so the report says which pair was nested ("" = none)
static std::atomic<int> nested{0}, ownerOfRlc{-1};
static std::mutex reportMutex;
static std::string nestedFirst;
static const char *lockName[4] = {"smuLock", "gpuLock", "umaLock", "rlcLock"};
struct IOLock { int id; std::mutex m; };
// the ids are set explicitly (a zero-initialised static array would give every lock id 0 and the fake would see nothing)
static IOLock *makeLock(int id) { IOLock *l = new IOLock(); l->id = id; return l; }
static IOLock *smuLock = makeLock(0), *gpuLock = makeLock(1), *umaLock = makeLock(2), *rlcLock = makeLock(3);
static int selfId() { return static_cast<int>(reinterpret_cast<uintptr_t>(pthread_self()) & 0xffff); }
static void IOLockLock(IOLock *l) {
    for (int i = 0; i < 4; i++)
        if (held[i].load() && i != l->id) {
            // counted, not fatal: the caller reports it. Taking a lock the taker already holds would deadlock the fake
            // just as it would the kernel, so only the nesting with a different lock is seen here.
            std::lock_guard<std::mutex> guard(reportMutex);
            if (nestedFirst.empty())
                nestedFirst = std::string(lockName[l->id]) + " taken while " + lockName[i] + " is held";
            nested++;
            return;
        }
    l->m.lock();
    held[l->id].store(1, std::memory_order_relaxed);
    if (l->id == 3) ownerOfRlc.store(selfId());
}
static void IOLockUnlock(IOLock *l) {
    assert(held[l->id].load());
    if (held[l->id].load() == 0) return;
    if (l->id == 3) ownerOfRlc.store(-1);
    held[l->id].store(0, std::memory_order_relaxed);
    l->m.unlock();
}
// ---- registers ----
static std::atomic<uint32_t> regs[0x10000];
static const uint32_t kRegSqCmd = 0x1260 + 0x111b, kRegRlcSafeMode = 0xa000 + 0x0980;
static uint32_t rreg(uint32_t r) { return regs[r & 0xffff].load(); }
static void wreg(uint32_t r, uint32_t v) {
    // the RLC register is written only by the thread that holds rlcLock
    if ((r & 0xffff) == (kRegRlcSafeMode & 0xffff)) assert(held[3].load() && ownerOfRlc.load() == selfId());
    regs[r & 0xffff].store(v);
}
static void IODelay(int) {}
static void IOLog(const char *, ...) {}
// ---- the SMU mailbox, recorded ----
struct Msg { uint32_t msg, arg; };
static std::vector<Msg> sent;
#define PHX_PPSMC_SetSoftMaxGfxClk 0x1Bu
#define PHX_PPSMC_SetHardMinGfxClk 0x1Cu
#define PHX_VRAM_SMU_TABLE_OFF 0x1200000ull
#define PHX_PSP_FENCE_REL 0x8000u
static int gPmCg = 0;
static volatile int gHangKills = 0;
static struct {
    int softMax{0}, hardMin{0}, dpmMin{400}, dpmMax{2700}, state{0}, cgState{0}, cgApplies{0};
} gPm;
static void OSIncrementAtomic(volatile int *p) { (*p)++; }
struct PhxBringup {
    int mmio = 1, gpuReady_ = 1;
    bool cgOn = false, cgSaved = false;
    uint32_t cgOld[6] = {}, cgChecks = 0;
    uint64_t ringOff = 0;
    bool gpuReady() { return gpuReady_ != 0; }
    bool pmSend(uint32_t msg, uint32_t arg) { sent.push_back({msg, arg}); return true; }
    void rlcSafeMode(bool enter) const;
    void cgPolicy();
    void killWaves(uint32_t vmid, bool all);
    bool pmSetRange(int lo, int hi);
};
"""
        bodies = table + funcs['rlcSafeMode'] + funcs['pmSetRange'] + funcs['cgPolicy'] + funcs['killWaves'] + funcs['pmTablePageOwned']
        for old, new_text in replace:
            self.assertIn(old, bodies, old)              # the mutation must really hit the staged code
            bodies = bodies.replace(old, new_text)
        return prologue, bodies, self.MAIN

    def test_lock_discipline_and_register_sequences(self):
        self.assertEqual(compile_and_run(''.join(self.build_harness())), 'ok\n')

    def test_the_harness_would_catch_a_broken_bracket(self):
        """Mutation checks: with the serialization taken out of the real bodies, the same harness must fail."""
        # 1. rlcSafeMode no longer takes rlcLock: the two-thread section sees two owners, or a write outside the lock
        with self.assertRaises(AssertionError):
            compile_and_run(''.join(self.build_harness(replace=[
                ('        if (rlcLock)\n            IOLockLock(rlcLock);\n', ''),
                ('        if (rlcLock)\n            IOLockUnlock(rlcLock);\n', ''),
            ])))
        # 2. killWaves leaves safe mode before SQ_CMD: the SQ_CMD write is then outside the bracket. The harness's
        #    wreg checks the RLC register only, so give the mutated build a wreg that checks SQ_CMD the same way
        #    (the check is the harness's, the mutation is in the real body)
        prologue, bodies, main = self.build_harness(replace=[
            ('    rlcSafeMode(true);\n    wreg(kRegSqCmd, 0x13u | (all ? 0u : (0x80u | (vmid & 0xfu) << 28)));\n    rlcSafeMode(false);\n',
             '    rlcSafeMode(true);\n    rlcSafeMode(false);\n    wreg(kRegSqCmd, 0x13u | (all ? 0u : (0x80u | (vmid & 0xfu) << 28)));\n'),
        ])
        guarded = prologue.replace(
            '    if ((r & 0xffff) == (kRegRlcSafeMode & 0xffff)) assert(held[3].load() && ownerOfRlc.load() == selfId());',
            '    if ((r & 0xffff) == (kRegRlcSafeMode & 0xffff) || (r & 0xffff) == (kRegSqCmd & 0xffff))\n'
            '        assert(held[3].load() && ownerOfRlc.load() == selfId());')
        self.assertNotEqual(guarded, prologue)
        with self.assertRaises(AssertionError):
            compile_and_run(guarded + bodies + main)
        # the same guard on the unmutated bodies passes: killWaves writes SQ_CMD inside safe mode
        self.assertEqual(compile_and_run(guarded + self.build_harness()[1] + main), 'ok\n')

    MAIN = r"""
int main() {
    PhxBringup me;
    // the fake can see nesting: prove it on a deliberate violation (rlcLock under smuLock), then start clean
    IOLockLock(smuLock);
    IOLockLock(rlcLock);
    assert(nested.load() == 1 && nestedFirst == "rlcLock taken while smuLock is held");
    IOLockUnlock(smuLock);
    assert(!held[0].load() && !held[3].load());
    nested.store(0);
    nestedFirst.clear();
    // ---- pmTablePageOwned: no ring; bringup5's ring (0x1100000..0x110D3FF); the TMR; rings touching the page ----
    assert(!pmTablePageOwned(0));
    assert(!pmTablePageOwned(0x1100000));
    assert(!pmTablePageOwned(0x1400000));
    assert(!pmTablePageOwned(0x11F7000));            // ring + cmd + fence (36 KiB) ends at 0x11FFFFF: the last byte below
    assert(pmTablePageOwned(0x11F7001));             // one byte further: its fence touches the page
    assert(!pmTablePageOwned(0x1200000 - 0x1000 - 0x8000 - 0x4000 - 0x400));
    assert(pmTablePageOwned(0x11FF000));             // its fence lands on the page
    assert(pmTablePageOwned(0x1200000));             // ring on the page
    assert(pmTablePageOwned(0x1200FF0));             // starts on the page
    assert(pmTablePageOwned(0x1200FFF));             // starts on the last byte of the page
    assert(!pmTablePageOwned(0x1201000));            // ring begins right above the page
    // ---- cgPolicy: off by default; on: six registers inside RLC safe mode, alone; off again: the saved values ----
    for (int i = 0; i < 6; i++) regs[kCgRegs[i] & 0xffff] = 0x11111111u * (i + 1);
    me.cgPolicy();
    assert(!me.cgOn && !me.cgSaved && gPm.cgApplies == 0 && gPm.cgState == 0);
    for (int i = 0; i < 6; i++) assert(regs[kCgRegs[i] & 0xffff] == 0x11111111u * (i + 1));
    gPmCg = 1;
    me.cgPolicy();
    assert(me.cgOn && me.cgSaved && gPm.cgApplies == 1 && gPm.cgState == 1);
    assert(regs[kCgRegs[0] & 0xffff] == kCgMgcgOverrideOn && regs[kCgRegs[1] & 0xffff] == kCgCgcgCglsCtrlOn);
    assert(regs[kCgRegs[2] & 0xffff] == kCgCgcgCglsCtrlOn && regs[kCgRegs[3] & 0xffff] == 0x00900100);
    assert(regs[kCgRegs[4] & 0xffff] == ((0x11111111u * 5) | 0x003c0000));
    assert(regs[kCgRegs[5] & 0xffff] == ((0x11111111u * 6) | 0x2));
    for (int i = 0; i < 6; i++) assert(me.cgOld[i] == 0x11111111u * (i + 1));
    // on, and the override register still holds: nothing is written, whatever the other five registers read
    for (int i = 1; i < 6; i++) regs[kCgRegs[i] & 0xffff] = 0xDEAD0000u + i;
    for (int i = 0; i < 64; i++) me.cgPolicy();
    assert(gPm.cgApplies == 1 && me.cgChecks != 0);
    for (int i = 1; i < 6; i++) assert(regs[kCgRegs[i] & 0xffff] == 0xDEAD0000u + i);
    // a GPU re-init set the override register again: it is noticed on the next 16th check and re-applied
    for (int i = 0; i < 6; i++) regs[kCgRegs[i] & 0xffff] = 0x55555555u;
    int applies = gPm.cgApplies;
    for (int i = 0; i < 16; i++) me.cgPolicy();
    assert(gPm.cgApplies == applies + 1);
    assert(regs[kCgRegs[0] & 0xffff] == kCgMgcgOverrideOn && regs[kCgRegs[3] & 0xffff] == 0x00900100);
    assert(regs[kCgRegs[4] & 0xffff] == (0x55555555u | 0x003c0000) && regs[kCgRegs[5] & 0xffff] == (0x55555555u | 0x2));
    // held: no further write in 32 more calls
    for (int i = 0; i < 32; i++) me.cgPolicy();
    assert(gPm.cgApplies == applies + 1);
    // off: the values saved at the first apply are put back, once
    gPmCg = 0;
    me.cgPolicy();
    assert(!me.cgOn && gPm.cgState == 0);
    for (int i = 0; i < 6; i++) assert(regs[kCgRegs[i] & 0xffff] == 0x11111111u * (i + 1));
    regs[kCgRegs[0] & 0xffff] = 0xABCu;
    me.cgPolicy();
    assert(regs[kCgRegs[0] & 0xffff] == 0xABCu);
    // not while the GPU is not up
    applies = gPm.cgApplies;
    gPmCg = 1; me.gpuReady_ = 0; me.cgPolicy(); assert(!me.cgOn && gPm.cgApplies == applies); me.gpuReady_ = 1;
    // ---- pmSetRange: HardMin is never sent above the live SoftMax ----
    gPm.softMax = 0; sent.clear();
    assert(me.pmSetRange(400, 2700));                        // first range: floor first
    assert(sent.size() == 2 && sent[0].msg == 0x1C && sent[0].arg == 400 && sent[1].msg == 0x1B && sent[1].arg == 2700);
    assert(gPm.hardMin == 400 && gPm.softMax == 2700);
    sent.clear(); assert(me.pmSetRange(1500, 2700));        // floor rises within the live ceiling: floor first
    assert(sent[0].msg == 0x1C && sent[0].arg == 1500 && sent[1].msg == 0x1B && sent[1].arg == 2700);
    gPm.softMax = 1000; sent.clear();
    assert(me.pmSetRange(1500, 2700));                      // floor would pass the live ceiling: ceiling first
    assert(sent[0].msg == 0x1B && sent[0].arg == 2700 && sent[1].msg == 0x1C && sent[1].arg == 1500);
    sent.clear(); assert(me.pmSetRange(400, 800));          // lowering: floor first
    assert(sent[0].msg == 0x1C && sent[0].arg == 400 && sent[1].msg == 0x1B && sent[1].arg == 800);
    assert(gPm.hardMin == 400 && gPm.softMax == 800);
    // ---- rlcSafeMode from two threads: exclusive from enter to exit, and rlcLock is held alone ----
    {
        std::atomic<int> inside{0}, maxInside{0}, bad{0};
        auto worker = [&](int n) {
            for (int i = 0; i < n; i++) {
                me.rlcSafeMode(true);                       // from here this thread owns RLC safe mode ...
                int now = ++inside, m = maxInside.load();
                while (now > m && !maxInside.compare_exchange_weak(m, now)) {}
                if (!(held[3].load() && !held[0].load() && !held[1].load() && !held[2].load())) bad++;
                std::this_thread::yield();
                --inside;
                me.rlcSafeMode(false);                      // ... until here: the other thread is blocked until then
            }
        };
        std::thread a(worker, 400), b(worker, 400);
        a.join(); b.join();
        assert(maxInside.load() == 1 && inside.load() == 0 && bad.load() == 0 && !held[3]);
    }
    // ---- killWaves: enter, SQ_CMD (one VMID, or every wave), exit ----
    regs[kRegRlcSafeMode & 0xffff] = 0;                      // the RLC takes the message at once
    me.killWaves(3, false);
    assert(regs[kRegSqCmd & 0xffff] == (0x13u | (0x80u | (3 & 0xfu) << 28)) && gHangKills == 1);
    assert(regs[kRegRlcSafeMode & 0xffff] == 0x1u && !held[3]);
    me.killWaves(0, true);
    assert(regs[kRegSqCmd & 0xffff] == 0x13u && gHangKills == 2);
    // nothing in this run nested a lock, and no lock is left held
    if (nested.load() != 0 || !nestedFirst.empty()) {
        printf("nested %d locks, first: %s\n", nested.load(), nestedFirst.c_str());
        return 1;
    }
    for (int i = 0; i < 4; i++) assert(!held[i].load());
    printf("ok\n");
}
"""


if __name__ == '__main__':
    unittest.main()
