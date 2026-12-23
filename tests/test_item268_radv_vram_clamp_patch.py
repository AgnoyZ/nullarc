#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Item 268: RADV Darwin VRAM clamp collision + 0009 duplicate-handle patch verification.

Offline only (no sudo, no GPU probe, no live bundle/kext/EFI/NVRAM changes).

Checks:
  - mesa-patches-build34/0010-radv-darwin-no-reserved3-vram-clamp.patch parses, touches only
    ac_darwin_budget.h, ac_darwin_drm.c and test/acd_budget_test.c, retires the legacy
    reserved[3..7] budget decode (acd_budget_valid() always false, acd_apply_budget() no-op)
    and makes acd_info_memory() report the kernel's real VRAM totals and usage.
  - 0009-radv-darwin-clear-bo-table-before-kext-free.patch and 0010 apply cleanly together,
    forward and reverse, when --mesa-source is given (temp copy only; the tree is read-only).
  - A C harness compiled with ASan/UBSan reproduces the exact acd_info_memory() calculation
    before vs after the patch for a NullArc Phoenix info block:
      vram_vis_total = 4800 MiB, vram_hi_total = 0, gtt_cap = 2048 MiB,
      reserved[3] = 1 (PHXN_SURF_SHARE_VERSION / PHXN_VCN_ABI), reserved[4..7] = {0,0,0,0}.
    Before: vram.total_heap_size == 0, APU DEVICE_LOCAL == 1365.33 MiB (-70%).
    After:  vram.total_heap_size == 4800 MiB, cpu_accessible_vram == 4800 MiB,
            APU DEVICE_LOCAL == 4565.33 MiB, VRAM_USAGE == real vram_total - vram_free.
"""
import argparse
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
PATCH_0009 = ROOT / 'mesa-patches-build34/0009-radv-darwin-clear-bo-table-before-kext-free.patch'
PATCH_0010 = ROOT / 'mesa-patches-build34/0010-radv-darwin-no-reserved3-vram-clamp.patch'
DRM = 'src/amd/common/darwin/ac_darwin_drm.c'
BUDGET = 'src/amd/common/darwin/ac_darwin_budget.h'
BUDGET_TEST = 'src/amd/common/darwin/test/acd_budget_test.c'
PATCHED_FILES = (DRM, BUDGET, BUDGET_TEST)
CC = shutil.which('clang') or shutil.which('cc') or 'cc'
SAN = ['-fsanitize=address,undefined', '-fno-sanitize-recover=all']

# The RADV APU heap split (radv_physical_device.c: radv_physical_device_init_mem_types and
# ac_fill_memory_info), reproduced exactly for the 780M: fix_vram_size rounds the VRAM total
# up to 256 MiB, visible_vram = min(vram, cpu_accessible_vram), total = gtt + visible, and
# DEVICE_LOCAL = align64(total * 2 / 3, gart_page_size = 4096).
APU_HELPER = r'''
#define MiB (1ull << 20)
static uint64_t align64(uint64_t v, uint64_t a) { return ((v + a - 1) / a) * a; }
static uint64_t fix_vram_size(uint64_t size) { return align64(size, 256 * MiB); }
static uint64_t apu_device_local(const struct drm_amdgpu_memory_info *m)
{
   const uint64_t gart_kb = (m->gtt.total_heap_size + 1023) / 1024;
   const uint64_t vram_kb = (fix_vram_size(m->vram.total_heap_size) + 1023) / 1024;
   const uint64_t vis_kb = (m->cpu_accessible_vram.total_heap_size + 1023) / 1024;
   const uint64_t gtt_size = gart_kb * 1024;
   const uint64_t vram_bytes = vram_kb * 1024;
   const uint64_t vis_bytes = vis_kb * 1024;
   const uint64_t visible = vram_bytes < vis_bytes ? vram_bytes : vis_bytes;
   const uint64_t total = gtt_size + visible;
   return align64((total * 2) / 3, 4096);
}
'''

# Before-patch input/assertions for the exact NullArc Phoenix info block.
NULLARC_INPUT = r'''
   memset(&g_info, 0, sizeof(g_info));
   g_info.abi_version = N48N_ABI_VERSION;
   g_info.kext_build = 36; /* kKextBuild */
   g_info.reserved[2] = 12; /* PHXN_ABI_MINOR */
   g_info.vram_vis_total = 4800ull << 20;
   g_info.vram_vis_free = (4800ull << 20) - (512ull << 20);
   g_info.vram_hi_total = 0;
   g_info.vram_hi_free = 0;
   g_info.gtt_cap = 2048ull << 20;
   g_info.gtt_used = 0;
   g_info.gtt_max_bo = 512ull << 20;
   g_info.reserved[3] = 1; /* PHXN_SURF_SHARE_VERSION / PHXN_VCN_ABI */
   /* reserved[4..7] = {0,0,0,0}: healthy-context recovery telemetry */
'''

BEFORE_ASSERT = r'''
   CHECK(m.vram.total_heap_size == 0);
   CHECK(m.cpu_accessible_vram.total_heap_size == 0);
   CHECK(usage == 0);
   CHECK(usage != (512ull << 20)); /* the real usage is 512 MiB */
   CHECK(dl == 1431658496ull); /* 1365.3359 MiB = align64(2/3 * 2048 MiB, 4096) */
   CHECK(fabs((double)dl / (double)MiB - 1365.33) < 0.05);
   CHECK(m.gtt.total_heap_size == (2048ull << 20));
'''

AFTER_ASSERT = r'''
   CHECK(m.vram.total_heap_size == (4800ull << 20));
   CHECK(m.vram.usable_heap_size == (4800ull << 20));
   CHECK(m.vram.heap_usage == (512ull << 20));
   CHECK(m.cpu_accessible_vram.total_heap_size == (4800ull << 20));
   CHECK(m.cpu_accessible_vram.usable_heap_size == (4800ull << 20));
   CHECK(usage == (512ull << 20));
   CHECK(usage == m.vram.heap_usage);
   CHECK(dl == 4787101696ull); /* 4565.3359 MiB = align64(2/3 * (4800 + 2048) MiB, 4096) */
   CHECK(fabs((double)dl / (double)MiB - 4565.33) < 0.05);
   CHECK(m.gtt.total_heap_size == (2048ull << 20));
   CHECK(m.gtt.max_allocation == (512ull << 20));
'''

HARNESS_COMMON = r'''
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "drm-uapi/amdgpu_drm.h"
#include "navi48_native_abi.h"
#include "ac_darwin_budget.h"

static int failures, checks;
#define CHECK(c) do { checks++; if (!(c)) { failures++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)
''' + APU_HELPER + r'''
static struct n48n_info g_info;
'''


def parse(text, expected_header='From: nullarc build34 maintainers\nSubject: [PATCH] '):
    """Parse a mailbox patch; return [(path, hunks)] with git-apply line accounting checked."""
    assert text.startswith(expected_header), 'mailbox header'
    assert 'SPDX-License-Identifier: MIT' in text.split('diff --git')[0], 'SPDX in the commit message'
    lines = text.splitlines()
    start = next(i for i, l in enumerate(lines) if l.startswith('diff --git '))
    body = lines[start:]
    files, i = [], 0
    while i < len(body):
        m = re.match(r'^diff --git a/(\S+) b/(\S+)$', body[i])
        assert m and m.group(1) == m.group(2), body[i]
        path = m.group(1)
        i += 1
        while i < len(body) and not body[i].startswith('--- '):
            assert re.match(r'^(?:index [0-9a-f]+\.\.[0-9a-f]+(?: \d+)?|old mode \d+|new mode \d+|'
                            r'new file mode \d+|deleted file mode \d+|similarity index \d+%)$', body[i]), body[i]
            i += 1
        assert body[i] == f'--- a/{path}', body[i]
        assert body[i + 1] == f'+++ b/{path}', body[i + 1]
        i += 2
        hunks = []
        while i < len(body) and body[i].startswith('@@'):
            hm = re.match(r'^@@ -(\d+)(?:,(\d+))? \+(\d+)(?:,(\d+))? @@(.*)$', body[i])
            assert hm, body[i]
            h = {'old': (int(hm.group(1)), int(hm.group(2) or 1)),
                 'new': (int(hm.group(3)), int(hm.group(4) or 1)), 'lines': []}
            i += 1
            while i < len(body) and not body[i].startswith('@@') and not body[i].startswith('diff --git '):
                l = body[i]
                assert l and l[0] in ' +-\\', repr(l)
                h['lines'].append(l)
                i += 1
            minus = sum(1 for l in h['lines'] if l[0] == '-')
            plus = sum(1 for l in h['lines'] if l[0] == '+')
            ctx = sum(1 for l in h['lines'] if l[0] == ' ')
            assert ctx + minus == h['old'][1], (path, h['old'], ctx, minus)
            assert ctx + plus == h['new'][1], (path, h['new'], ctx, plus)
            hunks.append(h)
        assert hunks, path
        files.append((path, hunks))
    assert files, 'no file diffs'
    return files


def added(hunks):
    return '\n'.join(l[1:] for h in hunks for l in h['lines'] if l[0] == '+')


def removed(hunks):
    return '\n'.join(l[1:] for h in hunks for l in h['lines'] if l[0] == '-')


def check_0010_semantics():
    text = PATCH_0010.read_text()
    files = parse(text)
    paths = [p for p, _ in files]
    assert paths == [BUDGET, DRM, BUDGET_TEST], paths
    by_path = dict(files)
    post_by_path = {p: '\n'.join(l[1:] for h in hs for l in h['lines'] if l[0] in ' +') for p, hs in files}

    budget_add = added(by_path[BUDGET])
    budget_rem = removed(by_path[BUDGET])
    budget_post = post_by_path[BUDGET]
    # The collision explanation must be present and name both ABI owners.
    for needle in ('PHXN_SURF_SHARE_VERSION', 'PHXN_VCN_ABI', 'reserved[4..7]', 'PhxNativeABI.h',
                   'N48N_BUDGET_VALID', 'recovery telemetry'):
        assert needle in budget_add, needle
    # acd_budget_valid() and acd_apply_budget() are retired (always false / no-op).
    assert re.search(r'acd_budget_valid\(const struct n48n_info \*k\)\s*\{\s*\(void\)k;\s*return false;',
                     budget_post), 'acd_budget_valid must always return false'
    assert re.search(r'acd_apply_budget\(struct drm_amdgpu_memory_info \*m, const struct n48n_info \*k, '
                     r'uint64_t vram_total,\s*uint64_t vis_total\)\s*\{\s*\(void\)m;\s*\(void\)k;\s*'
                     r'\(void\)vram_total;\s*\(void\)vis_total;\s*return false;', budget_post), \
        'acd_apply_budget must be a no-op'
    # No surviving decode of reserved[3..7] as a budget in the patched header.
    for banned in ('N48N_INFO_R_BUDGET_FLAGS', 'N48N_INFO_R_BUDGET_CAP_LO', 'N48N_INFO_R_BUDGET_AVAIL_LO',
                   'm->vram.total_heap_size = heap;', 'acd_budget_used', 'acd_budget_cap', 'acd_budget_avail'):
        assert banned not in budget_post, f'retired budget decoder still present: {banned}'
    assert 'N48N_INFO_R_BUDGET_FLAGS' in budget_rem and 'm->vram.total_heap_size = heap;' in budget_rem

    drm_add = added(by_path[DRM])
    drm_rem = removed(by_path[DRM])
    drm_post = post_by_path[DRM]
    assert '*(uint64_t *)out = vram_total - vram_free;' in drm_add
    assert 'acd_budget_used' not in drm_add, 'VRAM_USAGE must not consult the retired budget'
    assert 'acd_budget_valid(&k) ? acd_budget_used(&k) : vram_total - vram_free;' in drm_rem
    assert 'acd_apply_budget(m, &k, vram_total, k.vram_vis_total);' in drm_post
    # The real heap-total assignments are untouched (neither removed nor rewritten).
    assert 'm->vram.total_heap_size = vram_total;' not in drm_rem, 'heap totals must come from the kernel'
    assert 'm->cpu_accessible_vram.total_heap_size = k.vram_vis_total;' not in drm_rem
    assert 'm->vram.total_heap_size = heap;' not in drm_post

    test_add = added(by_path[BUDGET_TEST])
    assert 'CHECK(!acd_budget_valid(&k));' in test_add
    assert 'CHECK(!acd_apply_budget(&m, &k, total, vis));' in test_add
    assert 'k.reserved[2] = 12;' in test_add and 'k.reserved[N48N_INFO_R_BUDGET_FLAGS] = 1;' in test_add
    print('patch 0010 parses: 3 files, %d hunks, legacy reserved[3..7] clamp retired, '
          'VRAM_USAGE reports real totals'
          % sum(len(h) for _, h in files))


def check_0009_semantics():
    files = parse(PATCH_0009.read_text())
    assert [p for p, _ in files] == [DRM]
    hunks = files[0][1]
    assert len(hunks) == 2, len(hunks)
    a, r = added(hunks), removed(hunks)
    assert '(void)acd_kext_bo_free(dev->core->kext, c.handle);' in a
    h2 = [l[1:] for l in hunks[1]['lines'] if l[0] in ' +']
    clear = next(i for i, l in enumerate(h2) if 'dev->core->bos[bo->handle] = NULL;' in l)
    kfree = next(i for i, l in enumerate(h2) if 'int r2 = acd_kext_bo_free(dev->core->kext, bo->handle);' in l)
    assert clear < kfree, 'clear must precede the kext free'
    assert 'if (bo->handle < N48N_MAX_BOS && dev->core->bos[bo->handle] == bo)' in a
    assert '   int r2 = acd_kext_bo_free(dev->core->kext, bo->handle);\n' in r + '\n'
    print('patch 0009 parses: 2 hunks, clear precedes kext free, dup branch frees')


def compile_run(source, name, include_dirs, defines=()):
    with tempfile.TemporaryDirectory(prefix='item268-c-') as td:
        c_file = Path(td) / f'{name}.c'
        binary = Path(td) / name
        c_file.write_text(source)
        cmd = [CC, '-std=c11', '-O1', '-g', '-Wall', '-Wextra', '-Werror', *SAN,
               *[f'-I{d}' for d in include_dirs], *[f'-D{d}' for d in defines],
               str(c_file), '-o', str(binary), '-lm']
        built = subprocess.run(cmd, capture_output=True, text=True)
        assert built.returncode == 0, f'compile {name} failed:\n{built.stderr}'
        run = subprocess.run([str(binary)], capture_output=True, text=True, timeout=120)
        assert run.returncode == 0, f'{name} failed:\n{run.stdout}\n{run.stderr}'
        return run.stdout


STANDALONE_COMMON = r'''
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define N48N_ABI_VERSION 1u
#define AMDGPU_INFO_VRAM_USAGE 0x10u
#define AMDGPU_INFO_MEMORY 0x19u

struct n48n_info {
   uint32_t abi_version, kext_build, flags, vmid;
   uint64_t vram_vis_total, vram_vis_free;
   uint64_t vram_hi_total, vram_hi_free;
   uint64_t gtt_cap, gtt_used, gtt_max_bo;
   uint32_t reserved[8];
};
struct drm_amdgpu_heap_info {
   uint64_t total_heap_size, usable_heap_size, heap_usage, max_allocation;
};
struct drm_amdgpu_memory_info {
   struct drm_amdgpu_heap_info vram, cpu_accessible_vram, gtt;
};

static int failures, checks;
#define CHECK(c) do { checks++; if (!(c)) { failures++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)
''' + APU_HELPER + r'''
static struct n48n_info g_info;
'''


def standalone_c_harness():
    """Self-contained before/after replica of acd_info_memory() for no-Mesa runs."""
    source = STANDALONE_COMMON + r'''
/* ---- before patch: Navi48 ABI 1.10 reserved[3..7] budget decode (the colliding code) ---- */
static bool before_budget_valid(const struct n48n_info *k) { return (k->reserved[3] & 1u) != 0; }
static uint64_t before_cap(const struct n48n_info *k) { return (uint64_t)k->reserved[4] | ((uint64_t)k->reserved[5] << 32); }
static uint64_t before_avail(const struct n48n_info *k) { return (uint64_t)k->reserved[6] | ((uint64_t)k->reserved[7] << 32); }
static uint64_t before_used(const struct n48n_info *k) { uint64_t c = before_cap(k), a = before_avail(k); return c > a ? c - a : 0; }
static bool before_apply_budget(struct drm_amdgpu_memory_info *m, const struct n48n_info *k,
                                uint64_t vram_total, uint64_t vis_total)
{
   if (!before_budget_valid(k))
      return false;
   const uint64_t cap = before_cap(k), avail = before_avail(k);
   const uint64_t heap = vram_total < cap ? vram_total : cap;
   const uint64_t vis_max = vis_total * 3 / 4;
   m->vram.total_heap_size = heap;
   m->vram.usable_heap_size = heap;
   m->vram.heap_usage = before_used(k);
   m->vram.max_allocation = vis_max < avail ? vis_max : avail;
   const uint64_t vis_heap = vis_total < cap ? vis_total : cap;
   m->cpu_accessible_vram.total_heap_size = vis_heap;
   m->cpu_accessible_vram.usable_heap_size = vis_heap;
   return true;
}
static int before_info_memory(const struct n48n_info *k, uint32_t query, void *out)
{
   const uint64_t vram_total = k->vram_vis_total + k->vram_hi_total;
   const uint64_t vram_free = k->vram_vis_free + k->vram_hi_free;
   if (query == AMDGPU_INFO_VRAM_USAGE) {
      *(uint64_t *)out = before_budget_valid(k) ? before_used(k) : vram_total - vram_free;
      return 0;
   }
   struct drm_amdgpu_memory_info *m = out;
   memset(m, 0, sizeof(*m));
   m->vram.total_heap_size = vram_total;
   m->vram.usable_heap_size = vram_total;
   m->vram.heap_usage = vram_total - vram_free;
   m->vram.max_allocation = k->vram_vis_total * 3 / 4;
   m->cpu_accessible_vram.total_heap_size = k->vram_vis_total;
   m->cpu_accessible_vram.usable_heap_size = k->vram_vis_total;
   m->cpu_accessible_vram.heap_usage = k->vram_vis_total - k->vram_vis_free;
   m->cpu_accessible_vram.max_allocation = k->vram_vis_total * 3 / 4;
   before_apply_budget(m, k, vram_total, k->vram_vis_total);
   m->gtt.total_heap_size = k->gtt_cap;
   m->gtt.usable_heap_size = k->gtt_cap;
   m->gtt.heap_usage = k->gtt_used;
   m->gtt.max_allocation = k->gtt_max_bo;
   return 0;
}
/* ---- after patch: retired budget, real totals and real usage ---- */
static bool after_budget_valid(const struct n48n_info *k) { (void)k; return false; }
static bool after_apply_budget(struct drm_amdgpu_memory_info *m, const struct n48n_info *k,
                               uint64_t vram_total, uint64_t vis_total)
{
   (void)m; (void)k; (void)vram_total; (void)vis_total;
   return false;
}
static int after_info_memory(const struct n48n_info *k, uint32_t query, void *out)
{
   const uint64_t vram_total = k->vram_vis_total + k->vram_hi_total;
   const uint64_t vram_free = k->vram_vis_free + k->vram_hi_free;
   if (query == AMDGPU_INFO_VRAM_USAGE) {
      *(uint64_t *)out = vram_total - vram_free;
      return 0;
   }
   struct drm_amdgpu_memory_info *m = out;
   memset(m, 0, sizeof(*m));
   m->vram.total_heap_size = vram_total;
   m->vram.usable_heap_size = vram_total;
   m->vram.heap_usage = vram_total - vram_free;
   m->vram.max_allocation = k->vram_vis_total * 3 / 4;
   m->cpu_accessible_vram.total_heap_size = k->vram_vis_total;
   m->cpu_accessible_vram.usable_heap_size = k->vram_vis_total;
   m->cpu_accessible_vram.heap_usage = k->vram_vis_total - k->vram_vis_free;
   m->cpu_accessible_vram.max_allocation = k->vram_vis_total * 3 / 4;
   after_apply_budget(m, k, vram_total, k->vram_vis_total);
   m->gtt.total_heap_size = k->gtt_cap;
   m->gtt.usable_heap_size = k->gtt_cap;
   m->gtt.heap_usage = k->gtt_used;
   m->gtt.max_allocation = k->gtt_max_bo;
   return 0;
}
''' + r'''
int main(void)
{
''' + NULLARC_INPUT + r'''
   struct drm_amdgpu_memory_info m;
   uint64_t usage = 0;
   CHECK(before_info_memory(&g_info, AMDGPU_INFO_MEMORY, &m) == 0);
   CHECK(before_info_memory(&g_info, AMDGPU_INFO_VRAM_USAGE, &usage) == 0);
   const uint64_t dl = apu_device_local(&m);
   CHECK(dl == 1431658496ull);
   CHECK(m.vram.total_heap_size == 0 && m.cpu_accessible_vram.total_heap_size == 0);
   CHECK(usage == 0 && usage != (512ull << 20));

   memset(&m, 0, sizeof(m));
   usage = 0;
   CHECK(after_info_memory(&g_info, AMDGPU_INFO_MEMORY, &m) == 0);
   CHECK(after_info_memory(&g_info, AMDGPU_INFO_VRAM_USAGE, &usage) == 0);
   const uint64_t dl_after = apu_device_local(&m);
   CHECK(before_budget_valid(&g_info));
   CHECK(!after_budget_valid(&g_info));
   CHECK(m.vram.total_heap_size == (4800ull << 20));
   CHECK(m.cpu_accessible_vram.total_heap_size == (4800ull << 20));
   CHECK(usage == (512ull << 20));
   CHECK(dl_after == 4787101696ull);
   CHECK(fabs((double)dl / (double)MiB - 1365.33) < 0.05);
   CHECK(fabs((double)dl_after / (double)MiB - 4565.33) < 0.05);
   printf("standalone: before DEVICE_LOCAL %.2f MiB, after %.2f MiB, checks %d failures %d\n",
          (double)dl / (double)MiB, (double)dl_after / (double)MiB, checks, failures);
   return failures != 0;
}
'''
    out = compile_run(source, 'item268_standalone', include_dirs=[])
    print(out.strip())


def extract_function(source_text, signature):
    start = source_text.index(signature)
    brace = source_text.index('{', start)
    depth = 0
    for i in range(brace, len(source_text)):
        if source_text[i] == '{':
            depth += 1
        elif source_text[i] == '}':
            depth -= 1
            if depth == 0:
                return source_text[start:i + 1]
    raise ValueError(signature)


def real_harness(drm_text, before):
    fn = extract_function(drm_text, 'static int\nacd_info_memory(')
    # the extracted text starts with 'static int\nacd_info_memory('; keep it verbatim
    source = HARNESS_COMMON + r'''
struct acd_kext { int unused; };
struct acd_core { struct acd_kext *kext; };
struct acd_device { struct acd_core *core; };
static int acd_kext_query_info(struct acd_kext *k, struct n48n_info *info) { (void)k; *info = g_info; return 0; }
''' + fn + r'''
int main(void)
{
''' + NULLARC_INPUT + r'''
   struct acd_kext kext = {0};
   struct acd_core core = {&kext};
   struct acd_device dev = {&core};
   struct drm_amdgpu_info qi;
   struct drm_amdgpu_memory_info m;
   uint64_t usage = 0;
   memset(&qi, 0, sizeof(qi));
   qi.query = AMDGPU_INFO_MEMORY;
   CHECK(acd_info_memory(&dev, &qi, &m) == 0);
   qi.query = AMDGPU_INFO_VRAM_USAGE;
   CHECK(acd_info_memory(&dev, &qi, &usage) == 0);
   const uint64_t dl = apu_device_local(&m);
''' + (BEFORE_ASSERT if before else AFTER_ASSERT) + r'''
   ''' + ('CHECK(acd_budget_valid(&g_info));' if before else 'CHECK(!acd_budget_valid(&g_info));') + r'''
   printf("%s: DEVICE_LOCAL %.2f MiB, vram.total %llu MiB, cpu_accessible %llu MiB, usage %llu MiB, checks %d failures %d\n",
          BEFORE_PATCH ? "before" : "after",
          (double)dl / (double)MiB,
          (unsigned long long)(m.vram.total_heap_size >> 20),
          (unsigned long long)(m.cpu_accessible_vram.total_heap_size >> 20),
          (unsigned long long)(usage >> 20), checks, failures);
   return failures != 0;
}
'''
    return source


def check_mesa_source(mesa_source):
    mesa = mesa_source.resolve()
    for rel in PATCHED_FILES:
        assert (mesa / rel).is_file(), mesa / rel
    mesa_inc = [str(mesa / 'include'), str(mesa / 'include/darwin')]
    with tempfile.TemporaryDirectory(prefix='item268-mesa-apply-') as td:
        work = Path(td)
        originals = {}
        for rel in PATCHED_FILES:
            dst = work / rel
            dst.parent.mkdir(parents=True, exist_ok=True)
            originals[rel] = (mesa / rel).read_bytes()
            dst.write_bytes(originals[rel])
        # keep a pristine copy of the before header for the before harness
        before_inc = work / 'before-inc'
        before_inc.mkdir()
        (before_inc / 'ac_darwin_budget.h').write_bytes(originals[BUDGET])

        def apply(patch, *flags):
            p = subprocess.run(['git', 'apply', *flags, str(patch)], cwd=td, capture_output=True, text=True)
            assert p.returncode == 0, f'git apply {" ".join(flags)} {patch.name}: {p.stderr}'
            assert not p.stderr.strip(), f'git apply {" ".join(flags)} warned: {p.stderr}'

        # Sequential forward: 0009 then 0010, both --check clean at each step.
        apply(PATCH_0009, '--check')
        apply(PATCH_0009)
        apply(PATCH_0010, '--check')
        apply(PATCH_0010)
        patched_drm = (work / DRM).read_text()
        patched_budget = (work / BUDGET).read_text()
        assert 'BEFORE the kext frees the handle' in patched_drm
        assert 'return false;' in patched_budget and 'acd_budget_valid' in patched_budget
        assert 'acd_budget_used' not in patched_drm

        # Compile and run the tree's own updated acd_budget_test.c (ASan/UBSan).
        budget_test = work / BUDGET_TEST
        binary = work / 'acd_budget_test'
        cmd = [CC, '-std=gnu11', '-O1', '-g', '-Wall', '-Wextra', '-Werror', *SAN,
               '-I', str(work / 'src/amd/common/darwin'), *[a for p in mesa_inc for a in ('-I', p)],
               str(budget_test), '-o', str(binary)]
        built = subprocess.run(cmd, capture_output=True, text=True)
        assert built.returncode == 0, f'compile acd_budget_test failed:\n{built.stderr}'
        run = subprocess.run([str(binary)], capture_output=True, text=True, timeout=120)
        assert run.returncode == 0, f'acd_budget_test failed:\n{run.stdout}\n{run.stderr}'
        print('mesa acd_budget_test (patched):', run.stdout.strip())

        # Before/after harnesses built from the actual ac_darwin_drm.c acd_info_memory() text
        # and the actual before/after ac_darwin_budget.h.
        original_drm = originals[DRM].decode()
        before_src = real_harness(original_drm, before=True)
        after_src = real_harness(patched_drm, before=False)
        out = compile_run(before_src, 'item268_before',
                          include_dirs=[str(before_inc), *mesa_inc], defines=['BEFORE_PATCH=1'])
        print('mesa harness', out.strip())
        out = compile_run(after_src, 'item268_after',
                          include_dirs=[str(work / 'src/amd/common/darwin'), *mesa_inc],
                          defines=['BEFORE_PATCH=0'])
        print('mesa harness', out.strip())

        # Reverse sequentially together: -R 0010 then -R 0009 restores every byte.
        apply(PATCH_0010, '--check', '-R')
        apply(PATCH_0010, '-R')
        apply(PATCH_0009, '--check', '-R')
        apply(PATCH_0009, '-R')
        for rel in PATCHED_FILES:
            assert (work / rel).read_bytes() == originals[rel], f'reverse apply did not restore {rel}'

        # Also prove order independence: 0010 then 0009, then reverse both.
        apply(PATCH_0010, '--check')
        apply(PATCH_0010)
        apply(PATCH_0009, '--check')
        apply(PATCH_0009)
        apply(PATCH_0009, '--check', '-R')
        apply(PATCH_0009, '-R')
        apply(PATCH_0010, '--check', '-R')
        apply(PATCH_0010, '-R')
        for rel in PATCHED_FILES:
            assert (work / rel).read_bytes() == originals[rel], f'round trip did not restore {rel}'
        print(f'git apply --check forward and -R: clean (0 fuzz, 0 warnings) for 0009 + 0010 '
              f'sequentially in both orders on {mesa}; round trip restores the originals')


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--mesa-source', type=Path)
    args = ap.parse_args()
    check_0010_semantics()
    check_0009_semantics()
    standalone_c_harness()
    if args.mesa_source:
        check_mesa_source(args.mesa_source)
    else:
        print('no --mesa-source: standalone patch syntax/semantics + C/ASan harness only')
    return 0


if __name__ == '__main__':
    sys.exit(main())
