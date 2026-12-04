#!/usr/bin/env python3
"""Offline provenance check for the token-keyed nomination delta (Mesa patch 0010).

The CPU stand-in test (tests/test_mesa_nominate.cpp) compiles src/nmplugin/ac_darwin_nominate.h and
pins the state machine's rules. This check ties that header and the plugin seam to the patch Mesa
actually installs:

  - the patch adds src/amd/common/darwin/ac_darwin_nominate.h byte-for-byte identical to it;
  - the patch's ac_darwin_drm.c consumes, bounds-checks and reports the nomination, and reads the
    result by token;
  - the patch exports exactly the three v2 symbols the plugin resolves, and no longer the v1 ones;
  - the plugin resolves those exact names and the header it shares with the stand-in test is the
    same file.
No Mesa tree, compiler or GPU is touched.
"""
import re
import sys
from pathlib import Path

repo = Path(__file__).resolve().parents[1]
patch_path = repo / 'mesa-patches-phoenix-work' / '0010-radv-darwin-token-nominate-result.patch'
header_path = repo / 'src' / 'nmplugin' / 'ac_darwin_nominate.h'
plugin_c = repo / 'src' / 'nmplugin' / 'nvmtl_surf_share.c'
stand_in = repo / 'tests' / 'test_mesa_nominate.cpp'


def parse_patch(text):
    """Return {path: [added lines]} for every +++ b/<path> section."""
    files = {}
    current = None
    for line in text.splitlines():
        if line.startswith('+++ '):
            name = line[4:].strip()
            assert name.startswith('b/'), name
            current = name[2:]
            files[current] = []
        elif line.startswith('@@'):
            continue
        elif current is not None:
            if line.startswith('+') and not line.startswith('+++'):
                files[current].append(line[1:])
    return files


def main():
    text = patch_path.read_text()
    files = parse_patch(text)
    drm = files.get('src/amd/common/darwin/ac_darwin_drm.c')
    drm_h = files.get('src/amd/common/darwin/ac_darwin_drm.h')
    kext = files.get('src/amd/common/darwin/ac_darwin_kext.c')
    kext_h = files.get('src/amd/common/darwin/ac_darwin_kext.h')
    scanout = files.get('src/amd/vulkan/winsys/amdgpu/radv_darwin_scanout.c')
    scanout_h = files.get('src/amd/vulkan/winsys/amdgpu/radv_darwin_scanout.h')
    header_added = files.get('src/amd/common/darwin/ac_darwin_nominate.h')
    for name, part in [('ac_darwin_drm.c', drm), ('ac_darwin_drm.h', drm_h),
                       ('ac_darwin_kext.c', kext), ('ac_darwin_kext.h', kext_h),
                       ('radv_darwin_scanout.c', scanout), ('radv_darwin_scanout.h', scanout_h),
                       ('ac_darwin_nominate.h', header_added)]:
        assert part is not None, f'patch does not touch {name}'

    # 1. The installed header is the exact file the CPU stand-in test compiles.
    installed = '\n'.join(header_added) + '\n'
    source = header_path.read_text()
    assert installed == source, 'patch 0010 header differs from src/nmplugin/ac_darwin_nominate.h'
    assert '#include "../src/nmplugin/ac_darwin_nominate.h"' in stand_in.read_text()

    # 2. The import path consumes, checks the live connection, bounds-checks, reports, and answers by token.
    drm_text = '\n'.join(drm)
    for needle in ['acd_nominate_consume(&acd_nominate, cpu, size,',
                   'nominated_connection != acd_surf_share_current_connection()',
                   'acd_nominate_handle_fits(nominated, N48N_MAX_BOS)',
                   'acd_nominate_report(&acd_nominate, token,',
                   'acd_surf_share_host_import_result(uint64_t token']:
        assert drm_text.count(needle) >= 1, f'missing in 0010 ac_darwin_drm.c: {needle}'
    # every nominated exit reports: wrong connection, the wrap, the allocation failure and the fallback
    assert drm_text.count('acd_nominate_report(&acd_nominate, token,') == 4, 'reports != 4 exits'
    # the connection check and the bounds check both happen BEFORE the table index
    body = drm_text
    assert body.index('acd_surf_share_current_connection') < body.index('dev->core->bos[nominated] = nb')
    assert body.index('acd_nominate_handle_fits') < body.index('dev->core->bos[nominated] = nb')
    # the old single-slot helpers are gone
    for gone in ['acd_take_nominated_bo', 'acd_nominate_ptr', 'acd_nominate_size',
                 'acd_nominate_handle =', 'acd_nominate_handle;']:
        assert gone not in drm_text, f'0010 still adds {gone}'

    # 3. The kext layer owns the live connection and answers with acquire semantics.
    kext_text = '\n'.join(kext)
    kext_h_text = '\n'.join(kext_h)
    assert 'uint64_t\nacd_surf_share_current_connection(void)' in kext_text
    assert '__atomic_load_n(&acd_ss_adopted_connection, __ATOMIC_ACQUIRE)' in kext_text
    assert '__atomic_store_n(&acd_ss_adopted_connection' in kext_text
    assert 'acd_surf_share_current_connection(void);' in kext_h_text

    # 4. Exactly the v2 exports, and none of the old v1 names.
    scanout_text = '\n'.join(scanout)
    for sym in ['radv_darwin_surf_share_nominate_host_bo_v2',
                'radv_darwin_surf_share_clear_host_bo_v2',
                'radv_darwin_surf_share_host_import_result']:
        assert sym in scanout_text and sym in '\n'.join(scanout_h), f'missing export {sym}'
    for old in ['radv_darwin_surf_share_nominate_host_bo(',
                'radv_darwin_surf_share_clear_host_bo(']:
        assert old not in scanout_text and old not in '\n'.join(scanout_h), f'v1 export remains: {old}'

    # 5. The plugin resolves exactly those symbols.
    plugin = plugin_c.read_text()
    for sym in ['radv_darwin_surf_share_nominate_host_bo_v2',
                'radv_darwin_surf_share_clear_host_bo_v2',
                'radv_darwin_surf_share_host_import_result']:
        assert f'dlsym(icd_handle, "{sym}")' in plugin, f'plugin does not resolve {sym}'
    for old in ['"radv_darwin_surf_share_nominate_host_bo"', '"radv_darwin_surf_share_clear_host_bo"']:
        assert old not in plugin, f'plugin still resolves v1 symbol {old}'

    print('[PASS] patch 0010 installs the shared nomination header byte-for-byte; consume/bounds/'
          'report/result and the v2-only symbol seam match the plugin and the CPU stand-in')


if __name__ == '__main__':
    try:
        main()
    except AssertionError as e:
        print(f'[FAIL] {e}', file=sys.stderr)
        sys.exit(1)
