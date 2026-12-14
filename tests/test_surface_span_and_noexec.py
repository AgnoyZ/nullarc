#!/usr/bin/env python3
"""Offline provenance checks for the selector-23 length and Shared-BO permission fixes.

Two independent live defects are pinned here against the files that will actually be deployed:

  * the acceptance probe exported pitch*height (947264 for the default 641x361), which is not page aligned, so the
    kext backend refused EXPORT NoMemory. The probe, NVMTLDriver and the offline regression now share
    src/uapi/phx_surf_span.h and no caller re-implements the span formula;
  * the production RADV map of the nominated Shared BO used 0xe (read/write/exec); the kernel refuses an executable
    Shared BO, so ARM could only answer StaleHandle. Mesa patch 0011 carries the external/shared identity from the
    host import into the GemVa flags and omits ONLY the exec bit for that wrapper, while ordinary Host BOs,
    instructions and dma-buf imports keep their existing read/write/exec semantics.

No Mesa tree, compiler, GPU or kext is touched.
"""
import re
import sys
from pathlib import Path

repo = Path(__file__).resolve().parents[1]
patch_path = repo / 'mesa-patches-phoenix-work' / '0011-radv-darwin-shared-bo-non-exec.patch'
span_header = repo / 'src' / 'uapi' / 'phx_surf_span.h'
probe = repo / 'tools' / 'phx_surface_accept.mm'
plugin = repo / 'src' / 'nmplugin' / 'NVMTLDevice.m'
unit = repo / 'tests' / 'test_mesa_shared_noexec.cpp'
kernel = repo / 'src' / 'phxbringup' / 'core' / 'mm' / 'bo_table.cpp'


def parse_patch(text):
    """Return {path: [added lines]}, {path: [context+added lines]}, {path: [removed lines]} from a unified diff."""
    added, view, removed = {}, {}, {}
    current = None
    for line in text.splitlines():
        if line.startswith('+++ '):
            name = line[4:].strip()
            assert name.startswith('b/'), name
            current = name[2:]
            added.setdefault(current, [])
            view.setdefault(current, [])
            removed.setdefault(current, [])
        elif line.startswith('@@'):
            continue
        elif current is not None:
            if line.startswith('+') and not line.startswith('+++'):
                added[current].append(line[1:])
                view[current].append(line[1:])
            elif line.startswith(' '):
                view[current].append(line[1:])
            elif line.startswith('-') and not line.startswith('---'):
                removed[current].append(line[1:])
    return added, view, removed


def check_span_rule():
    header = span_header.read_text()
    assert 'static inline int phx_surface_export_span(' in header
    assert 'align & (align - 1)' in header and 'span < visible_bytes' in header
    assert 'UINT64_MAX - (align - 1)' in header

    p = probe.read_text()
    assert '#include "../src/uapi/phx_surf_span.h"' in p
    # producer and consumer both derive the span from the same helper; no raw pitch*h length may remain in a
    # selector-23 EXPORT argument list. (The self-check additionally exercises the helper directly.)
    assert 'phx_surface_export_span(visible, (uint64_t)alloc,' in p, 'producer does not use the shared helper'
    assert 'phx_surface_export_span(visible, IOSurfaceGetAllocSize(s),' in p, 'consumer does not use the shared helper'
    assert '(uint64_t)pitch * h, PHX_SS_C_PERM_READ' not in p, 'probe still exports the unaligned visible end'
    assert 'length == wantLen' in p and 'exportLen' in p
    assert 'visible rows' in p and 'export span' in p

    n = plugin.read_text()
    assert '#include "../uapi/phx_surf_span.h"' in n
    # Every span the plugin derives -- the bind, the host import, and the lazy epoch re-import of a long-lived
    # wrapper -- goes through the ONE helper. The count is a lower bound so a new import site may not fork the rule.
    assert n.count('phx_surface_export_span(') >= 2, 'plugin bind and import must share the helper'
    upgrade_at = n.find('static void nvmtl_surface_upgrade_root_locked(')
    if upgrade_at >= 0:
        brace = n.index('{', upgrade_at)
        depth, end = 1, brace + 1
        while depth:
            depth += (n[end] == '{') - (n[end] == '}')
            end += 1
        assert 'phx_surface_export_span(' in n[upgrade_at:end], \
            'the lazy epoch upgrade must use the shared helper'
    assert 'alloc + al - 1' not in n, 'plugin still re-implements the span formula inline'
    print('[PASS] the probe and NVMTLDriver share one page-aligned export/import span rule')


def check_noexec_patch():
    text = patch_path.read_text()
    added, view, removed = parse_patch(text)
    expected = {
        'src/amd/common/ac_linux_drm.c',
        'src/amd/common/ac_linux_drm.h',
        'src/amd/common/darwin/ac_darwin_drm.c',
        'src/amd/common/darwin/ac_darwin_drm.h',
        'src/amd/vulkan/winsys/amdgpu/radv_amdgpu_bo.c',
        'src/amd/vulkan/winsys/amdgpu/radv_amdgpu_bo.h',
    }
    assert set(added) == expected, f'0011 touches unexpected files: {set(added) ^ expected}'

    drm_c = '\n'.join(added['src/amd/common/darwin/ac_darwin_drm.c'])
    drm_h = '\n'.join(added['src/amd/common/darwin/ac_darwin_drm.h'])
    linux_c = '\n'.join(added['src/amd/common/ac_linux_drm.c'])
    linux_h = '\n'.join(added['src/amd/common/ac_linux_drm.h'])
    bo_c = '\n'.join(view['src/amd/vulkan/winsys/amdgpu/radv_amdgpu_bo.c'])
    bo_h = '\n'.join(added['src/amd/vulkan/winsys/amdgpu/radv_amdgpu_bo.h'])

    # the external identity is the ONLY wrapper the plugin nominated (0009 already sets amdgpu_bo.external)
    assert 'acd_bo_is_external(amdgpu_bo_handle bo)' in drm_c and 'bo->external' in drm_c
    assert 'bool acd_bo_is_external(amdgpu_bo_handle bo)' in drm_h
    assert 'ac_drm_bo_is_external(ac_drm_bo bo)' in linux_c
    assert 'acd_bo_is_external(bo.abo)' in linux_c
    assert 'ac_drm_bo_is_external(ac_drm_bo bo)' in linux_h
    assert 'return false;' in linux_c   # non-Darwin: no external BO concept, nothing changes
    assert 'bool external;' in bo_h

    # permission rule: READABLE always, EXECUTABLE only when NOT external, WRITEABLE unless read-only
    assert 'flags = AMDGPU_VM_PAGE_READABLE;' in bo_c
    assert re.search(r'if \(!external\)\s*\n\s*flags \|= AMDGPU_VM_PAGE_EXECUTABLE;', bo_c)
    # the ordinary read/write lines are untouched: the patch deletes no existing permission bit
    bo_removed = '\n'.join(removed['src/amd/vulkan/winsys/amdgpu/radv_amdgpu_bo.c'])
    assert 'AMDGPU_VM_PAGE_WRITEABLE' not in bo_removed
    assert 'RADEON_FLAG_READ_ONLY' not in bo_removed
    # pressing the point home: EXEC is not removed globally, and the kernel refusal is untouched
    assert 'AMDGPU_VM_PAGE_EXECUTABLE' in bo_c
    assert 'if (b->backing == Backing::Shared && (flags & kVmPageExecutable))' in kernel.read_text()

    # the production host-import entry carries the identity into the map, stores it, and every later map uses it
    assert 'const bool external = ac_drm_bo_is_external(buf_handle);' in bo_c
    assert 'bo->external = external;' in bo_c
    assert re.search(r'radv_amdgpu_bo_va_op\(ws, kms_handle, 0, size, va, 0, 0, AMDGPU_VA_OP_MAP, external\)',
                     bo_c), 'from_ptr does not pass the external identity to the map'
    assert 'AMDGPU_VA_OP_REPLACE, bo->external);' in bo_c
    assert 'AMDGPU_VA_OP_UNMAP, bo->external);' in bo_c

    # ordinary objects: the allocation path, pad page and dma-buf import still pass false
    assert 'radv_amdgpu_bo_va_op(ws, kms_handle, 0, size, va, flags, 0, AMDGPU_VA_OP_MAP, false);' in bo_c
    assert 'AMDGPU_VA_OP_MAP, false);' in bo_c
    assert 'radv_amdgpu_bo_va_op(ws, 0, 0, size, bo->base.va, 0, AMDGPU_VM_PAGE_PRT, AMDGPU_VA_OP_MAP, false);' in bo_c

    # the CPU stand-in exists and pins the same rule for a refused map as for success
    u = unit.read_text()
    assert 'VM_PAGE_READABLE | VM_PAGE_WRITEABLE' in u
    assert 'no EXEC' in u and 'shared_owned' in u and 'bo_freed' in u
    print('[PASS] patch 0011 scopes the no-exec permission to the canonical Shared wrapper; ordinary objects and '
          'the kernel Shared/exec refusal are unchanged')


def main():
    check_span_rule()
    check_noexec_patch()
    return 0


if __name__ == '__main__':
    try:
        sys.exit(main())
    except AssertionError as e:
        print(f'[FAIL] {e}', file=sys.stderr)
        sys.exit(1)
