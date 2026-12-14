#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""mesa-patches-build34/0009: the patch parses, carries both hunks, and applies cleanly.

CPU only. With --mesa-source it also runs `git apply --check` forward and reverse on a
throwaway copy of that tree's src/amd/common/darwin/ (read-only on the tree itself);
without it, only the in-repo checks run.
"""
import argparse
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
PATCH = ROOT / 'mesa-patches-build34/0009-radv-darwin-clear-bo-table-before-kext-free.patch'
TARGET = 'src/amd/common/darwin/ac_darwin_drm.c'


def parse(text):
    """Return (hunks): each a list of (kind, line) with kind in ' ', '+', '-', and check the
    hunk headers' line accounting the way git apply does."""
    lines = text.splitlines()
    start = next(i for i, l in enumerate(lines) if l.startswith('diff --git '))
    body = lines[start:]
    assert body[0] == f'diff --git a/{TARGET} b/{TARGET}', body[0]
    assert body[1] == f'--- a/{TARGET}', body[1]
    assert body[2] == f'+++ b/{TARGET}', body[2]
    hunks, cur = [], None
    i = 3
    while i < len(body):
        m = re.match(r'^@@ -(\d+)(?:,(\d+))? \+(\d+)(?:,(\d+))? @@(.*)$', body[i])
        if not m:
            break
        cur = {'old': (int(m.group(1)), int(m.group(2) or 1)), 'new': (int(m.group(3)), int(m.group(4) or 1)), 'lines': []}
        hunks.append(cur)
        i += 1
        while i < len(body) and not body[i].startswith('@@'):
            l = body[i]
            assert l and l[0] in ' +-\\', repr(l)
            cur['lines'].append(l)
            i += 1
    assert hunks, 'no hunks'
    for h in hunks:
        minus = sum(1 for l in h['lines'] if l[0] == '-')
        plus = sum(1 for l in h['lines'] if l[0] == '+')
        ctx = sum(1 for l in h['lines'] if l[0] == ' ')
        assert ctx + minus == h['old'][1], (h['old'], ctx, minus)
        assert ctx + plus == h['new'][1], (h['new'], ctx, plus)
    return hunks


def added(hunks):
    return '\n'.join(l[1:] for h in hunks for l in h['lines'] if l[0] == '+')


def removed(hunks):
    return '\n'.join(l[1:] for h in hunks for l in h['lines'] if l[0] == '-')


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--mesa-source', type=Path)
    args = ap.parse_args()
    text = PATCH.read_text()
    assert text.startswith('From: nullarc build34 maintainers\nSubject: [PATCH] '), 'mailbox header'
    assert 'SPDX-License-Identifier: MIT' in text.split('diff --git')[0], 'SPDX in the commit message'
    hunks = parse(text)
    assert len(hunks) == 2, f'expected exactly 2 hunks, got {len(hunks)}'

    a, r = added(hunks), removed(hunks)
    # hunk 1: the dup branch releases the kernel BO before -EIO
    assert '(void)acd_kext_bo_free(dev->core->kext, c.handle);' in a
    assert 'if (dup) {' in '\n'.join(l[1:] for l in hunks[0]['lines'] if l[0] in ' +') and \
        'return -EIO;' in '\n'.join(l[1:] for l in hunks[0]['lines'] if l[0] in ' +')
    # hunk 2: acd_bo_free clears under bo_lock, with the bound, BEFORE the kext free
    h2 = [l[1:] for l in hunks[1]['lines'] if l[0] in ' +']
    clear = next(i for i, l in enumerate(h2) if 'dev->core->bos[bo->handle] = NULL;' in l)
    kfree = next(i for i, l in enumerate(h2) if 'int r2 = acd_kext_bo_free(dev->core->kext, bo->handle);' in l)
    assert clear < kfree, 'clear must precede the kext free'
    assert 'if (bo->handle < N48N_MAX_BOS && dev->core->bos[bo->handle] == bo)' in a
    assert '   int r2 = acd_kext_bo_free(dev->core->kext, bo->handle);\n' in r + '\n', 'old free-first line removed'
    assert 'if (dev->core->bos[bo->handle] == bo)' in r, 'old unbounded clear removed'
    assert 'ac_darwin_drm.c' in text and 'ac_darwin_kext' not in text.split('diff --git')[1], 'only the drm file changes'
    print(f'patch parses: 2 hunks, +{sum(1 for h in hunks for l in h["lines"] if l[0] == "+")} '
          f'-{sum(1 for h in hunks for l in h["lines"] if l[0] == "-")} lines, clear precedes kext free, dup branch frees')

    if args.mesa_source:
        src = args.mesa_source.resolve() / TARGET
        assert src.is_file(), src
        with tempfile.TemporaryDirectory(prefix='bo-handle-dup-apply-') as td:
            work = Path(td) / TARGET
            work.parent.mkdir(parents=True)
            shutil.copyfile(src, work)
            def apply(*flags):
                p = subprocess.run(['git', 'apply', *flags, str(PATCH)], cwd=td, capture_output=True, text=True)
                assert p.returncode == 0, f'git apply {" ".join(flags)}: {p.stderr}'
                assert not p.stderr.strip(), f'git apply {" ".join(flags)} warned: {p.stderr}'
            original = src.read_bytes()
            apply('--check')                      # pristine tree: forward check is clean
            apply()                               # forward apply
            patched = work.read_bytes()
            assert patched != original and b'BEFORE the kext frees the handle' in patched
            apply('--check', '-R')                # patched tree: reverse check is clean
            apply('-R')                           # reverse apply restores the original bytes
            assert work.read_bytes() == original, 'reverse apply did not restore the original'
            print(f'git apply --check forward and -R: clean (0 fuzz, 0 warnings) on {src}; round trip restores the original')
    return 0


if __name__ == '__main__':
    sys.exit(main())
