#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""build34 opt-in --with-apu-mem-budgets: the staged all-client memory accounting is exact, UMA-aware and composes.

The flag is off by default: every existing recipe stages byte-for-byte as before. With it, PhxBringup counts the BO
memory it wires for all clients (debug.phx_mem_bytes, phx_mem_peak), caps it (phx_mem_cap_mb), counts why an
allocation was refused (phx_mem_ref_*) and reports larger per-client pools. What these tests prove, offline:

  - control invariance: without the flag nothing changes, in any recipe (compared with the commit before the flag);
  - anchor drift: each anchor matches exactly once, a doubled or deleted anchor is refused, so is a second application;
  - what is counted: a BO the kernel wires (CPU-visible, wired high pool, GTT, host import) is charged once, when it is
    certain to be made, and given back once, in boRelease(). A high-UMA pool BO is carve-out memory and is never
    charged. Every refusal is counted, and nothing is charged for a refused or failed allocation;
  - zombie deferral (--with-bo-fence-retire): a BO freed while the GPU may still read it stays charged until it is
    reaped, because its memory is still wired; released exactly once, never twice;
  - the real memCharge() / memUncharge() bodies, run under ASan+UBSan against concurrent threads: the total never
    passes the cap by more than the one in-flight charge, never goes below zero, and the peak is never understated;
  - composition: with --with-smu-pm both oid lists register and unregister once, whatever order they are applied in;
  - the enlarged caps are the PR's numbers.
"""
from pathlib import Path
import importlib.util
import re
import subprocess
import sys
import tempfile
import threading
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tools'))
from build34_uma_stage import stage_driver  # noqa: E402
from upstream34_layout import apu_mem_budgets as budgets  # noqa: E402

DRIVER = ROOT / 'src/phxbringup/PhxBringup.cpp'
BASE_COMMIT = '64612c5'   # the commit before --with-apu-mem-budgets existed
FULL = dict(with_vcn_power=True, with_uma_local_nc=True, with_uma_zero_clflush=True, with_bo_fence_retire=True,
            with_smu_pm=True)
RECIPES = ({}, dict(with_vcn_power=True), dict(with_bo_fence_retire=True), dict(with_smu_pm=True),
           dict(with_bo_fence_retire=True, with_smu_pm=True),
           dict(with_vcn_power=True, with_uma_local_nc=True, with_uma_zero_clflush=True, with_bo_fence_retire=True),
           FULL)


def head_stage():
    """stage_driver as of BASE_COMMIT (loaded from git, never from the working tree)."""
    source = subprocess.run(['git', 'show', f'{BASE_COMMIT}:tools/build34_uma_stage.py'], cwd=ROOT,
                            capture_output=True, text=True, check=True).stdout
    module = importlib.util.module_from_spec(importlib.util.spec_from_loader('baseline_stage', loader=None))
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
    """{name: body} for every out-of-line function of the staged driver (Class::x, and the file-static helpers)."""
    found = {}
    for pattern, name_group in ((r'^(?:[A-Za-z_][\w:<>\*& ]*?[\s\*&])?(\w+)::(\w+)\([^;{]*?\)\s*(?:const\s*)?\{', 2),
                                (r'^static [^\n(]*?\b(mem\w+)\([^;{]*?\)\s*\{', 1)):
        for m in re.finditer(pattern, source, re.M):
            if m.group(name_group) not in found:
                found[m.group(name_group)] = method(source, m.group(0))
    return found


def compile_and_run(source: str, sanitizer='address,undefined', extra=()):
    """Compile C++ with every warning an error and the sanitizer fatal, run it, return its output."""
    with tempfile.TemporaryDirectory() as temp:
        path, binary = Path(temp) / 'test.cpp', Path(temp) / 'test'
        path.write_text(source)
        built = subprocess.run(['clang++', '-std=c++17', '-O1', '-g', '-Wall', '-Wextra', '-Wno-unused-function',
                                f'-fsanitize={sanitizer}', '-fno-sanitize-recover=all', *extra, '-pthread',
                                str(path), '-o', str(binary)], capture_output=True, text=True)
        assert built.returncode == 0, built.stderr
        result = subprocess.run([str(binary)], capture_output=True, text=True, timeout=120)
        assert result.returncode == 0, result.stderr or result.stdout
        return result.stdout


class BudgetsStaging(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.driver = DRIVER.read_bytes()
        cls.baseline = head_stage()

    def staged(self, on=True, **kwargs):
        return stage_driver(self.driver, with_apu_mem_budgets=on, **kwargs).decode('utf-8')

    def test_control_invariance_without_the_flag(self):
        for kwargs in RECIPES:
            with self.subTest(kwargs=kwargs):
                self.assertEqual(stage_driver(self.driver, **kwargs), self.baseline.stage_driver(self.driver, **kwargs))
                on = dict(kwargs, with_smu_pm=kwargs.get('with_smu_pm', False))
                self.assertEqual(stage_driver(self.driver, with_apu_mem_budgets=False, **kwargs),
                                 self.baseline.stage_driver(self.driver, **kwargs))
        # and the flag is keyword-only and off by default
        self.assertNotIn('phx_mem_', self.baseline.stage_driver(self.driver, **FULL).decode())

    def test_anchor_drift_is_refused(self):
        staged = self.staged(False)
        with self.assertRaisesRegex(ValueError, 'anchor drift'):
            budgets.candidate_driver('not the staged driver')
        self.assertEqual(len(budgets.REPLACEMENTS), 11)
        for old, new in budgets.REPLACEMENTS:
            with self.subTest(anchor=old[:56]):
                self.assertEqual(staged.count(old), 1)
                self.assertIn(new, budgets.candidate_driver(staged).decode())
                with self.assertRaisesRegex(ValueError, 'anchor drift'):
                    budgets.candidate_driver(staged.replace(old, old + old, 1))
                with self.assertRaisesRegex(ValueError, 'anchor drift'):
                    budgets.candidate_driver(staged.replace(old, '', 1))
        # a second application would double every charge: refused by the presence of the module
        with self.assertRaisesRegex(ValueError, 'anchor drift'):
            budgets.candidate_driver(budgets.candidate_driver(staged))
        # the raw baseline is refused: the staging moved its anchors
        with self.assertRaisesRegex(ValueError, 'anchor drift'):
            budgets.candidate_driver(self.driver)
        with self.assertRaisesRegex(ValueError, 'SHA-256 mismatch'):
            stage_driver(b'x', with_apu_mem_budgets=True)

    def test_enlarged_pools_are_the_upstream_numbers(self):
        plain, patched = self.staged(False), self.staged(True)
        for name, value in (('kVisTotal', 1024), ('kHiTotal', 3072), ('kGttCap', 2048), ('kGttMaxBo', 512)):
            self.assertRegex(patched, r'static constexpr uint64_t ' + name + r' = ' + str(value) + r'ull << 20;\n')
        # the two caps this fork adds on its own are not the PR's to change: untouched
        for line in ('static constexpr uint64_t kUmaFullGttCap = 2048ull << 20;',
                     'static constexpr uint64_t kHostCap = 4096ull << 20, kHostMaxBo = 1024ull << 20;'):
            self.assertEqual(patched.count(line), plain.count(line), line)
            self.assertEqual(patched.count(line), 1)
        # kPtChunks keeps the UMA staging's value (the PR's 256 is a page-table size, not a memory budget)
        pt = [l.strip() for l in patched.splitlines() if 'kPtChunks =' in l]
        self.assertEqual(pt, ['static constexpr uint32_t kPtChunkBytes = 64u << 10, kPtChunkPages = kPtChunkBytes / 4096, kPtChunks = 192;'])
        self.assertEqual((budgets.VIS_TOTAL, budgets.HI_TOTAL, budgets.GTT_CAP, budgets.GTT_MAX_BO),
                         (1024 << 20, 3072 << 20, 2048 << 20, 512 << 20))
        self.assertEqual(budgets.DEFAULT_CAP_MB, 6144)
        self.assertIn('static int gMemCapMb = 6144;', patched)

    def test_only_the_budget_paths_change(self):
        for kwargs in ({}, dict(with_bo_fence_retire=True), dict(with_smu_pm=True), FULL):
            with self.subTest(kwargs=kwargs):
                plain, patched = self.staged(False, **kwargs), self.staged(True, **kwargs)
                # build34 identity and the other modules' markers: exactly as before
                self.assertEqual(patched.count('#define PHX_KEXT_BUILD 34u\n'), 1)
                self.assertEqual(patched.count('#define PHX_KEXT_BUILD'), 1)
                for marker in ('case PHX_PPSMC_PowerUpVcn:', 'reapZombies(false);', 'pmSetRange(gPm.dpmMin, gPm.dpmMax);',
                               'rlcSafeMode(true);', 'owner->umaAlloc(umaOwnerId, size, align, umaAlloc)',
                               'PHX_VRAM_SMU_TABLE_OFF'):
                    self.assertEqual(patched.count(marker), plain.count(marker), marker)
                a, b = functions(plain), functions(patched)
                # six existing functions change: the three allocation paths, the one release path, and the two sysctl
                # sites. Nothing else is touched, nothing is removed.
                self.assertEqual(sorted(n for n in a if b[n] != a[n]),
                                 ['boRelease', 'doBoCreate', 'doBoImportHost', 'doGemVa', 'newUserClient', 'stop', 'vmPte'])
                self.assertEqual(sorted(set(b) - set(a)), ['memCharge', 'memRefused', 'memUncharge'])
                self.assertEqual(set(a) - set(b), set())
                # in particular the release paths and the zombie machinery keep their shape: boRelease only gains the
                # uncharge, after the high-UMA return
                # (that list is the whole guarantee: every other function is byte-identical, zombie machinery included)
                release = b['boRelease']
                self.assertLess(release.index('if (b.uma) {'), release.index('memUncharge(b.size);'))
                self.assertLess(release.index('memUncharge(b.size);'), release.index('b = Bo{};', release.index('memUncharge')))
                self.assertEqual(release.count('memUncharge('), 1)
                self.assertEqual(release.count('return;'), 1)   # the high-UMA return, before the uncharge

    def test_charge_sites_and_refusal_counters(self):
        patched = self.staged(True, **FULL)
        create = method(patched, 'IOReturn IOAccelPhxNativeClient::doBoCreate(')
        imp = method(patched, 'IOReturn IOAccelPhxNativeClient::doBoImportHost(')
        gemva = method(patched, 'IOReturn IOAccelPhxNativeClient::doGemVa(')
        vmpte = method(patched, 'uint64_t *PhxBringup::vmPte(')
        # calls only (the definitions are excluded): two charges in the whole driver, the wired BO and the host import
        # (a charge is a condition: "if (!memCharge(size)) return kIOReturnNoMemory;")
        self.assertEqual(re.findall(r'memCharge\((\w+)\)\)', patched), ['size', 'size'])
        self.assertEqual(patched.count('if (!memCharge(size))\n        return kIOReturnNoMemory;'), 2)
        self.assertEqual(create.count('if (!memCharge(size))'), 1)
        self.assertEqual(imp.count('if (!memCharge(size))'), 1)
        # and four uncharges: boRelease gives the BO back once, and each failure after a charge rolls it back (the BO's
        # kernel allocation, the import's descriptor, the import's prepare)
        self.assertEqual(re.findall(r'memUncharge\((\w+(?:\.\w+)?)\);', patched), ['size', 'b.size', 'size', 'size'])
        self.assertEqual(re.findall(r'\bmemUncharge\(([^)]*)\)', patched).count('b.size'), 1)
        self.assertIn('memUncharge(b.size);', method(patched, 'void IOAccelPhxNativeClient::boRelease('))
        # each refusal is reported from exactly one place. Eight go through memRefused() (counted, and the first 32
        # logged with the calling process); the page-table one is a bare atomic: vmPte() runs for every level of every
        # mapping, so it must not log.
        for counter, where in (('gMemRefVis', create), ('gMemRefHi', create), ('gMemRefGtt', create),
                               ('gMemRefMaps', gemva), ('gMemRefAlloc', create), ('gMemRefHost', imp)):
            self.assertEqual(len(re.findall(r'memRefused\(&' + counter + r'\b', patched)), 1, counter)
            self.assertIn(counter, where, counter)
        # handles: refused from the BO path and the host-import path
        self.assertEqual(len(re.findall(r'memRefused\(&gMemRefHandles\b', patched)), 2)
        self.assertEqual(create.count('memRefused(&gMemRefHandles'), 1)
        self.assertEqual(imp.count('memRefused(&gMemRefHandles'), 1)
        # the cap, from inside the charge
        self.assertEqual(len(re.findall(r'memRefused\(&gMemRefCap\b', patched)), 1)
        self.assertIn('memRefused(&gMemRefCap', method(patched, 'static bool memCharge('))
        # the page table: counted only when a mapping asked for a table and the context had no room
        self.assertEqual(re.findall(r'(\w+)\(&gMemRefPt\)', patched), ['OSIncrementAtomic'])
        self.assertIn('if (!alloc || c.used >= c.pages) {\n                if (alloc)\n                    OSIncrementAtomic(&gMemRefPt);',
                      vmpte)
        # counted only for a mapping that asked for a table (alloc), and the function still returns nullptr there
        self.assertLess(vmpte.index('OSIncrementAtomic(&gMemRefPt)'), vmpte.index('return nullptr;', vmpte.index('if (!(*e & 1))')))
        self.assertNotIn('IOLog', vmpte)
        # nothing writes a counter except its own report: each is named for its declaration, its oid and its reports
        # (handles has two reports: the BO path and the host-import path)
        expected = {counter: 3 for counter in ('Vis', 'Hi', 'Gtt', 'Cap', 'Maps', 'Pt', 'Alloc', 'Host')}
        expected.update(Handles=4, Logged=3)
        for suffix, count in expected.items():
            self.assertEqual(len(re.findall(r'\bgMemRef' + suffix + r'\b', patched)), count, suffix)
        # the counters reported are exactly the nine the module declares, and each has exactly one oid
        reported = set(re.findall(r'memRefused\(&(gMemRef\w+)', patched)) | set(re.findall(r'OSIncrementAtomic\(&(gMemRef\w+)', patched))
        declared = {'gMemRef' + c[0].upper() + c[1:] for c in budgets.REFUSAL_COUNTERS}
        reported.discard('gMemRefLogged')                           # the log throttle, not a refusal counter
        self.assertEqual(reported, declared)                       # every declared counter is reported, none extra
        oids = re.search(r'static struct sysctl_oid \*const kMemOids\[\] = \{(.*?)\};', patched, re.S).group(1)
        names = re.findall(r'&sysctl__debug_(phx_mem_\w+)', oids)
        self.assertEqual(tuple(names), budgets.OID_NAMES)
        self.assertEqual(len(names), 12)
        self.assertEqual(len(set(names)), 12)
        for name in names:
            # declared once and listed once. The nine read-only counters are declared through PHX_MEM_RO(name, ...),
            # the three others by SYSCTL_QUAD / SYSCTL_INT with OID_AUTO, name,
            self.assertEqual(len(re.findall(r'(?:OID_AUTO, |PHX_MEM_RO\()' + name + r',', patched)), 1, name)
            self.assertEqual(len(re.findall(r'&sysctl__debug_' + name + r'\b(?!\w)', patched)), 1, name)


    def test_composes_with_smu_pm_in_either_order(self):
        # both modules insert before the same two sysctl anchors; each insert ends with its own anchor, so the anchors
        # stay single-match and the two lists are each registered and unregistered once, whatever the order
        both = self.staged(True, with_smu_pm=True, with_bo_fence_retire=True)
        for oid_list in ('kMemOids', 'kPmOids'):
            self.assertEqual(both.count(f'for (struct sysctl_oid *o : {oid_list})\n            sysctl_register_oid(o);'), 1)
            self.assertEqual(both.count(f'for (struct sysctl_oid *o : {oid_list})\n            sysctl_unregister_oid(o);'), 1)
        new_user = method(both, 'IOReturn PhxBringup::newUserClient(')
        self.assertLess(new_user.index('sysctl_register_oid(&sysctl__debug_phx_bo_close_busy);'),
                        new_user.index('for (struct sysctl_oid *o : kPmOids)'))
        stop = method(both, 'void PhxBringup::stop(')
        self.assertLess(stop.index('for (struct sysctl_oid *o : kMemOids)'), stop.index('gSysctlUp = 0;'))
        # applying the two modules in the other order gives the same text but for which of the loops comes first
        from upstream34_layout import smu_pm
        plain = stage_driver(self.driver, with_bo_fence_retire=True).decode()
        order_a = smu_pm.candidate_driver(budgets.candidate_driver(plain)).decode()          # budgets first
        order_b = budgets.candidate_driver(smu_pm.candidate_driver(plain)).decode()          # SMU PM first (stage_driver)
        self.assertEqual(order_b, both)
        loop = r'for \(struct sysctl_oid \*o : k\w+Oids\)\n\s+sysctl_\w+_oid\(o\);\n'
        self.assertEqual(sorted(re.findall(loop, order_a)), sorted(re.findall(loop, order_b)))
        self.assertEqual(len(re.findall(loop, order_a)), 4)
        self.assertEqual(re.sub(loop, '', order_a), re.sub(loop, '', order_b))
        # the accounting itself does not depend on the SMU module at all
        for name in ('memCharge', 'memUncharge', 'memRefused', 'doBoCreate', 'boRelease', 'doBoImportHost'):
            self.assertEqual(functions(order_a)[name], functions(order_b)[name], name)




class RealAccountingUnderSanitizers(unittest.TestCase):
    """The real memCharge() / memUncharge() / memRefused() bodies from the staged source, under ASan+UBSan.

    The kernel's atomics are faked with real GCC builtins on volatile 64-bit values, so every interleaving the kernel
    could see is one this harness can produce too."""

    @classmethod
    def setUpClass(cls):
        cls.patched = stage_driver(DRIVER.read_bytes(), with_apu_mem_budgets=True, **FULL).decode()

    def build(self):
        funcs = functions(self.patched)
        for name in ('memRefused', 'memCharge', 'memUncharge'):
            self.assertIn(name, funcs, name)
        # the counters and the cap come from the staged source itself (declaration through the last refusal counter)
        start = self.patched.index('static volatile SInt64 gMemBytes, gMemPeak;')
        end = self.patched.index('    gMemRefAlloc, gMemRefHost, gMemRefLogged;\n') + len('    gMemRefAlloc, gMemRefHost, gMemRefLogged;\n')
        globals_ = self.patched[start:end]
        self.assertIn('static int gMemCapMb = 6144;', globals_)
        prologue = r"""
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cassert>
#include <thread>
#include <atomic>
#include <vector>
#include <string>
#include <cstdarg>
#include <mutex>
using SInt32 = int32_t;
using SInt64 = int64_t;
using UInt64 = uint64_t;
// ---- the kernel's atomics and log ----
static SInt32 OSIncrementAtomic(volatile SInt32 *p) { return __sync_fetch_and_add(p, 1); }
static SInt64 OSAddAtomic64(SInt64 by, volatile SInt64 *p) { return __sync_fetch_and_add(p, by); }
static bool OSCompareAndSwap64(UInt64 was, UInt64 now, volatile UInt64 *p) {
    return __sync_bool_compare_and_swap(p, was, now);
}
static std::atomic<int> logged{0};
static std::vector<std::string> logLines;
static std::mutex logMutex;
static void IOLog(const char *fmt, ...) {
    char buf[512];
    va_list ap; va_start(ap, fmt); vsnprintf(buf, sizeof(buf), fmt, ap); va_end(ap);
    std::lock_guard<std::mutex> guard(logMutex);
    logLines.emplace_back(buf);
    logged++;                                   // one line logged
}
static int proc_selfpid() { return 4242; }
static void proc_selfname(char *name, int size) { snprintf(name, size, "TestApp"); }
""" + globals_
        bodies = funcs['memRefused'] + funcs['memCharge'] + funcs['memUncharge']
        return prologue, bodies

    def test_lifecycle_wired_uma_and_zombies(self):
        """The accounting rule: wired BOs and host imports counted once each, high-UMA BOs never, zombies until reaped."""
        prologue, bodies = self.build()
        main = r"""
// ---- a model of the client's BO table and the fork's lifecycle, on the real accounting functions ----
struct Bo { uint64_t size = 0; bool host = false, uma = false; bool live = false; };
static const int kMaxBos = 64;
struct Client {
    Bo bos[kMaxBos];
    std::vector<Bo> zombies;        // --with-bo-fence-retire: freed while the GPU may still read them
    bool gpuBusy = false;
    bool allocFails = false, prepareFails = false, importBudgetFull = false;
    // doBoCreate's wired path (UMA-pool BOs return before it): a handle is found, the bytes are reserved, then made
    int create(uint64_t size, bool uma, bool *refusedByCap) {
        *refusedByCap = false;
        int h = -1;
        for (int i = 1; i < kMaxBos; i++) if (!bos[i].live) { h = i; break; }
        if (h < 0) { memRefused(&gMemRefHandles, "BO handle", size); return -1; }
        if (uma) {                                   // the high-UMA pool: carve-out memory, not wired RAM
            bos[h] = Bo{size, false, true, true};
            return h;
        }
        if (!memCharge(size)) { *refusedByCap = true; return -1; }
        if (allocFails) { memUncharge(size); memRefused(&gMemRefAlloc, "kernel allocation", size); return -1; }
        bos[h] = Bo{size, false, false, true};
        return h;
    }
    int importHost(uint64_t size) {
        int h = -1;
        for (int i = 1; i < kMaxBos; i++) if (!bos[i].live) { h = i; break; }
        if (h < 0) { memRefused(&gMemRefHandles, "BO handle (host import)", size); return -1; }
        if (importBudgetFull) { memRefused(&gMemRefHost, "host import", size); return -1; }
        if (!memCharge(size)) return -1;
        if (allocFails) { memUncharge(size); return -1; }           // the descriptor could not be made
        if (prepareFails) { memUncharge(size); return -1; }         // prepare() failed
        bos[h] = Bo{size, true, false, true};
        return h;
    }
    // boRelease(): the one place wired memory is given back, after the high-UMA return
    void release(Bo &b) {
        if (b.uma) { b = Bo{}; return; }
        memUncharge(b.size);
        b = Bo{};
    }
    // doBoFree(): freed while the GPU may still read it -> kept as a zombie (a wired one's memory is still wired)
    void free(int h) {
        Bo &b = bos[h];
        if (!b.live) return;
        // as doBoFree(): either kind of BO is kept as a zombie while the GPU may still read it
        if (gpuBusy) { zombies.push_back(b); b = Bo{}; return; }
        release(b);
    }
    // reapZombies(): the GPU has retired the work that could read them
    void reap() {
        for (Bo &z : zombies) release(z);
        zombies.clear();
    }
};
static int gMemBytesNow() { return (int)gMemBytes; }
int main() {
    Client c;
    const int MiB = 1 << 20, KiB = 1 << 20;
    bool byCap = false;
    // ---- wired BOs are charged when made ----
    int a = c.create(16 * MiB, false, &byCap);
    assert(a > 0 && !byCap && gMemBytes == 16 * MiB && gMemPeak == 16 * MiB);
    int b = c.create(48 * MiB, false, &byCap);
    assert(b > 0 && gMemBytes == 64 * MiB && gMemPeak == 64 * MiB);
    // ---- a high-UMA BO is not charged: it is carve-out memory ----
    int u = c.create(512 * MiB, true, &byCap);
    assert(u > 0 && !byCap && gMemBytes == 64 * MiB && gMemPeak == 64 * MiB);
    // ---- a host import is charged (the caller's pages, prepared) ----
    int i = c.importHost(32 * MiB);
    assert(i > 0 && gMemBytes == 96 * MiB && gMemPeak == 96 * MiB);
    // ---- free with the GPU idle: given back at once ----
    c.free(b);
    assert(gMemBytes == 48 * MiB);
    // ---- free with the GPU busy: a zombie, still counted until reaped; reaped once, released once ----
    c.gpuBusy = true;
    c.free(a);
    assert(c.zombies.size() == 1 && gMemBytes == 48 * MiB);        // its 16 MiB are still wired
    c.free(a);                                                     // a second free of the same handle: nothing
    assert(c.zombies.size() == 1 && gMemBytes == 48 * MiB);
    c.gpuBusy = false;
    c.reap();
    assert(gMemBytes == 32 * MiB && c.zombies.empty());
    c.reap();                                                      // reaping nothing changes nothing
    assert(gMemBytes == 32 * MiB);
    // ---- a UMA BO freed while the GPU is busy is a zombie that gives nothing back ----
    c.gpuBusy = true;
    c.free(u);
    assert(c.zombies.size() == 1 && gMemBytes == 32 * MiB);
    c.gpuBusy = false;
    c.reap();
    assert(gMemBytes == 32 * MiB && gMemPeak == 96 * MiB);        // never below what was really held
    // ---- an allocation that fails after the charge gives the bytes back and is not counted ----
    c.allocFails = true;
    int f = c.create(64 * MiB, false, &byCap);
    assert(f < 0 && !byCap && gMemBytes == 32 * MiB);
    int g = c.importHost(64 * MiB);
    assert(g < 0 && gMemBytes == 32 * MiB);
    c.allocFails = false; c.prepareFails = true;
    g = c.importHost(64 * MiB);
    assert(g < 0 && gMemBytes == 32 * MiB);
    c.prepareFails = false;
    // ---- the cap: a BO that would pass it is refused, nothing is reserved, and the refusal is counted ----
    gMemCapMb = 100;                                               // 32 MiB are held
    int big = c.create(69 * MiB, false, &byCap);                   // 32 + 69 = 101 > 100
    assert(big < 0 && byCap && gMemBytes == 32 * MiB);
    int fit = c.create(68 * MiB, false, &byCap);                   // 32 + 68 = 100: exactly at the cap is allowed
    assert(fit > 0 && !byCap && gMemBytes == 100 * MiB);
    // a high-UMA BO is never refused by the cap: it is not wired
    int u2 = c.create(4096ull * MiB, true, &byCap);
    assert(u2 > 0 && !byCap && gMemBytes == 100 * MiB);
    // a host import is refused by the cap too
    int hi = c.importHost(MiB);
    assert(hi < 0 && gMemBytes == 100 * MiB);
    gMemCapMb = 0;                                                 // 0 = no cap
    int uncapped = c.create(8192ull * MiB, false, &byCap);
    assert(uncapped > 0 && !byCap && gMemBytes == 8292ull * MiB);
    c.free(uncapped);
    assert(gMemBytes == 100 * MiB);
    gMemCapMb = 6144;
    // ---- everything released: exactly zero, never below ----
    c.gpuBusy = true;
    for (int h = 1; h < kMaxBos; h++) c.free(h);                   // freeAll(): frees what it finds
    c.reap();                                                      // and then reaps the zombies
    for (int h = 1; h < kMaxBos; h++) assert(!c.bos[h].live);
    assert(gMemBytes == 0 && c.zombies.empty());
    // the peak is the most that was ever wired at once: 100 MiB at the cap, then the 8 GiB BO with the cap off
    assert(gMemPeak == 8292ull * MiB);
    assert(gMemPeak > gMemBytes);                                  // and it is a high-water mark, not a running total
    // ---- the refusal counters: each counted the number of times it was the reason ----
    assert(gMemRefVis == 0 && gMemRefHi == 0 && gMemRefGtt == 0 && gMemRefMaps == 0 && gMemRefPt == 0);
    assert(gMemRefCap == 2);                                       // the 69 MiB BO and the 1 MiB import
    assert(gMemRefAlloc == 1);                                     // the failed wired allocation
    assert(gMemRefHost == 0 && gMemRefHandles == 0);
    // ---- an unpaired release is held at zero, not wrapped, and is logged ----
    assert(logged.load() > 0);
    const int before = logged.load();
    memUncharge(4096);
    assert(gMemBytes == 0);
    assert(logged.load() == before + 1);
    // ---- refusals are logged only for the first 32, and always counted ----
    gMemRefLogged = 0; logged.store(0); logLines.clear();
    gMemRefCap = 0;
    for (int n = 0; n < 100; n++) memRefused(&gMemRefCap, "phx_mem_cap_mb", 4096);
    assert(gMemRefCap == 100 && logged.load() == 32);
    assert(logLines[0].find("phx_mem_cap_mb refused 4 KiB for TestApp[4242]") != std::string::npos);
    printf("ok\n");
}
"""
        self.assertEqual(compile_and_run(prologue + bodies + main), 'ok\n')

    CONCURRENT_MAIN = r"""
// Eight clients allocating and freeing at once against a 1 MiB cap, on the real memCharge() / memUncharge().
static std::atomic<long long> highest{0}, belowZero{0};
static void client(int id, int iterations, int sizeMax, long long cap) {
    std::vector<uint64_t> held;
    uint64_t x = static_cast<uint64_t>(id) * 7919u + 17u;        // xorshift64: cheap, deterministic per thread
    auto next = [&](uint64_t n) {
        x ^= x << 13; x ^= x >> 7; x ^= x << 17;
        return x % n;
    };
    for (int i = 0; i < iterations; i++) {
        if (!held.empty() && next(3) == 0) {
            memUncharge(held.back());
            held.pop_back();
        } else {
            const uint64_t size = (1 + next(sizeMax)) * 4096ull;
            if (memCharge(size))
                held.push_back(size);
        }
        // what another client could see right now: a settled total, or one that includes reservations not yet rolled back
        const long long now = gMemBytes;
        long long hi = highest.load();
        while (now > hi && !highest.compare_exchange_weak(hi, now)) {}
        if (now < 0) belowZero++;
        assert(now <= cap + 8ll * 256ll * 1024ll);               // cap + every client's largest in-flight reservation
    }
    for (uint64_t size : held) memUncharge(size);
}
int main() {
    const int threads = 8, iterations = 20000, sizeMax = 64;      // each BO: 4 KiB .. 256 KiB
    const long long cap = 1024ll * 1024ll;
    gMemCapMb = 1;                                                // 1 MiB: a few BOs' worth, so the cap is hit constantly
    std::vector<std::thread> ts;
    for (int t = 0; t < threads; t++) ts.emplace_back(client, t, iterations, sizeMax, cap);
    for (auto &t : ts) t.join();
    // never below zero, and everything given back: no charge was lost, none given back twice
    assert(belowZero.load() == 0 && gMemBytes == 0);
    // the cap was really in play
    assert(gMemRefCap > 0 && highest.load() > 0);
    // the peak the driver records is set only after the cap check passed, so it can never be above the cap, and it is
    // a true high-water mark of what was held
    assert(gMemPeak > 0 && gMemPeak <= cap);
    assert(gMemPeak % 4096 == 0);
    printf("ok\n");
}
"""

    def test_concurrent_clients_never_pass_the_cap_or_go_below_zero(self):
        """Many clients at once: the recorded peak never exceeds the cap, the total never goes below zero, all is given back."""
        prologue, bodies = self.build()
        self.assertEqual(compile_and_run(prologue + bodies + self.CONCURRENT_MAIN), 'ok\n')

    def test_the_harness_would_catch_a_check_then_add_charge(self):
        """Mutation check: with PR #17's original charge (compare, then add) the same test must see the cap passed.

        Two clients that read the same total are both told yes, and the peak then records a total above the cap."""
        prologue, bodies = self.build()
        original = bodies[bodies.index('static bool memCharge('):bodies.index('static void memUncharge(')]
        # the staged body reserves first: the add comes before the comparison
        self.assertLess(original.index('OSAddAtomic64(bytes, &gMemBytes)'), original.index('static_cast<uint64_t>(now) >'))
        # PR #17's charge, whole: read the total, compare, and only then add to it
        check_then_add = r"""static bool memCharge(uint64_t size) {
    const int capMb = gMemCapMb;
    if (capMb > 0 && static_cast<uint64_t>(gMemBytes) + size > (static_cast<uint64_t>(capMb) << 20)) {
        memRefused(&gMemRefCap, "phx_mem_cap_mb", size);
        return false;
    }
    const SInt64 now = OSAddAtomic64(static_cast<SInt64>(size), &gMemBytes) + static_cast<SInt64>(size);
    for (SInt64 peak = gMemPeak; now > peak; peak = gMemPeak)
        if (OSCompareAndSwap64(static_cast<UInt64>(peak), static_cast<UInt64>(now), reinterpret_cast<volatile UInt64 *>(&gMemPeak)))
            break;
    return true;
}
"""
        self.assertNotEqual(original, check_then_add)
        self.assertIn('static_cast<uint64_t>(gMemBytes) + size >', check_then_add)
        self.assertNotIn('static_cast<uint64_t>(gMemBytes) + size >', original)      # the staged body does not do it
        mutated = bodies.replace(original, check_then_add)
        self.assertNotEqual(mutated, bodies)
        # the mutated body is sound on its own terms: the single-threaded lifecycle (which never races) still passes it
        src = open(__file__).read()
        lifecycle_main = re.search(r'def test_lifecycle_wired_uma_and_zombies\(self\):.*?main = r"""(.*?)"""\n',
                                   src, re.S).group(1)
        self.assertEqual(compile_and_run(prologue + mutated + lifecycle_main), 'ok\n')
        with self.assertRaises(AssertionError) as caught:
            compile_and_run(prologue + bodies.replace(original, check_then_add) + self.CONCURRENT_MAIN)
        # it is the cap that is seen passed: the peak the driver recorded, or a total another client saw
        message = str(caught.exception)
        self.assertRegex(message, r'gMemPeak > 0 && gMemPeak <= cap|now <= cap \+ 8ll')


if __name__ == '__main__':
    unittest.main()
