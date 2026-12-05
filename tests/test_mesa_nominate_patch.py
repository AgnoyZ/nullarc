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

    # 6. Patch 0013 supersedes the capable-only admit: registration and authorization are separate. A gate-off
    #    connection is registered with its per-context lifetime ordinal; the wrap predicate asks the provider for
    #    the live epoch and authorization at the import point, so the plugin's same-connection HELLO
    #    renegotiation authorizes NEW surfaces without reopening anything. The v3 ABI is the only one used; a
    #    numeric io_connect_t reused by a later context is a different lifetime, not the same connection.
    provider_patch = repo / 'mesa-patches-phoenix-work' / '0008-radv-darwin-surface-share-provider.patch'
    iokit = parse_patch(provider_patch.read_text()).get('src/amd/common/darwin/ac_darwin_iokit.c')
    assert iokit is not None, '0008 does not touch ac_darwin_iokit.c'
    # 0008 is the historical provider install; 0013 changes its call site. Both remain readable as records.
    assert 'p->adopt_connection((uint64_t)conn, &capable)' in '\n'.join(iokit)

    split_patch = repo / 'mesa-patches-phoenix-work' / '0013-radv-darwin-surface-share-registration.patch'
    split = parse_patch(split_patch.read_text())
    split_h = '\n'.join(split.get('src/amd/common/darwin/ac_darwin_kext.h', []))
    split_c = '\n'.join(split.get('src/amd/common/darwin/ac_darwin_kext.c', []))
    split_iokit = '\n'.join(split.get('src/amd/common/darwin/ac_darwin_iokit.c', []))
    split_drm = '\n'.join(split.get('src/amd/common/darwin/ac_darwin_drm.c', []))
    for name, text in [('ac_darwin_kext.h', split_h), ('ac_darwin_kext.c', split_c),
                       ('ac_darwin_iokit.c', split_iokit), ('ac_darwin_drm.c', split_drm)]:
        assert text, f'0013 does not touch {name}'

    # The provider ABI is v3, with the lifetime pair on adopt/clear and the live reads Mesa needs.
    assert '#define ACD_SURF_SHARE_PROVIDER_VERSION 3' in split_h
    assert 'void *(*adopt_connection)(uint64_t connection, uint64_t registration, int *capable_out);' in split_h
    assert 'void (*clear_registration)(uint64_t connection, uint64_t registration);' in split_h
    assert 'uint64_t (*registration_epoch)(uint64_t connection, uint64_t registration);' in split_h
    assert 'int (*authorized)(uint64_t connection, uint64_t registration);' in split_h
    assert 'acd_surf_share_nomination_authorized(uint64_t connection, uint64_t epoch)' in split_h
    assert 'acd_surf_share_current_registration(struct acd_surf_share_registration *out)' in split_h
    # 0012 owns the per-context ordinal; 0013 carries it through the transport identity and the v3 provider call.
    assert 'c->registration' in split_iokit
    assert 'acd_kext_set_identity(*out, (uint64_t)conn, c->registration);' in split_iokit

    # Exactly ONE admit call site, and it runs whether or not the HELLO granted SURFSHARE. A gate-off connection
    # is registered (capable == 0) so it can be renegotiated later; only an unknown ABI/dead port admits nothing.
    assert split_iokit.count('p->adopt_connection(') == 1, 'more than one admit call site'
    assert 'acd_surf_share_adopt_connection((uint64_t)conn, c->registration);' in split_iokit
    assert '!p->adopt_connection' not in split_iokit, 'adoption still requires a capable HELLO'
    # The successful-adopt branch (not the capability) is what records the lifetime; capable == 0 is registered.
    assert 'if (p->adopt_connection((uint64_t)conn, c->registration, &capable))' in split_iokit
    assert 'registered without SURFSHARE' in split_iokit

    # The wrap predicate is the live lifetime + gate check, not a numeric equality with one process global.
    assert 'nominated && !acd_surf_share_nomination_authorized(nominated_connection, nominated_epoch)' in split_drm
    assert 'nominated_connection != acd_surf_share_current_connection()' not in split_drm
    assert 'registration > registration' in split_c   # a stale late adopt cannot replace a newer lifetime
    assert 'acd_surf_share_forget_connection(k->connection, k->registration)' in split_c

    # The plugin implements exactly that v3 struct and refuses an older ABI; it never resolves an internal setter.
    assert 'g_ss_provider.version = 3;' in plugin
    assert 'available() != 3' in plugin
    assert 'g_ss_provider.registration_epoch = nvmtl_ss_provider_registration_epoch;' in plugin
    assert 'g_ss_provider.authorized = nvmtl_ss_provider_authorized;' in plugin
    assert 'acd_surf_share_adopt_connection' not in plugin, 'plugin references an internal Mesa setter'
    for sym in ['radv_darwin_surf_share_nominate_host_bo_v2',
                'radv_darwin_surf_share_clear_host_bo_v2',
                'radv_darwin_surf_share_host_import_result']:
        assert f'dlsym(icd_handle, "{sym}")' in plugin
    assert 'acd_surf_share_adopt_connection' not in scanout_text, 'exported setter appeared'

    # 0013 carries the host test that drives the real ac_darwin_kext.c through a fake v3 provider: gate-off
    # registration, live authorization, numeric reuse, A/B interleaving and lifetime-keyed receipts.
    split_test = '\n'.join(split.get('src/amd/common/darwin/test/acd_kext_registration_test.c', []))
    assert split_test, '0013 does not install the registration host test'
    for needle in ['acd_surf_share_nomination_authorized', 'acd_surf_share_adopt_connection',
                   'acd_kext_set_identity', '.version = 3']:
        assert needle in split_test, f'host test does not exercise {needle}'

    print('[PASS] patch 0010 installs the shared nomination header byte-for-byte; consume/bounds/'
          'report/result and the v2-only symbol seam match the plugin and the CPU stand-in; patch 0013 separates '
          'registration (even gate-off, per lifetime) from live authorization, and the plugin implements v3')


if __name__ == '__main__':
    try:
        main()
    except AssertionError as e:
        print(f'[FAIL] {e}', file=sys.stderr)
        sys.exit(1)
