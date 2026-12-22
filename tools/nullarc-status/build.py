#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 yzddmr6 and contributors.
# Modified for NullArcStatus (NullArc / ThinkBook 16 G6+ AHP) by NullArc Contributors, 2026 (BSD-2-Clause-Patent).
"""Build, bundle and ad-hoc sign NullArcStatus.app into OUTPUT, on macOS or cross-compiling on another system.

Ported from yzddmr6/ErhaiStatus (commit f8a592f925c4b17701b66b7a0e8b21e913e82e07, BSD-2-Clause-Patent).
The environment names the tools: SDK (a macOS SDK directory), CC (clang), LD (ld64), SIGNER (an rcodesign command
line), ARCHS (the architectures) and LIPO (default lipo). On a stock macOS host all of them are discovered through
xcrun and codesign, so `python3 tools/nullarc-status/build.py OUTPUT` works with no extra environment.
The app's name, identifier, author and repository are defined here only; the app reads them from its Info.plist.
"""
import argparse
import json
import os
from pathlib import Path
import platform
import plistlib
import re
import shlex
import shutil
import subprocess

ROOT = Path(__file__).resolve().parent
NAME = 'NullArcStatus'
IDENTIFIER = 'com.nullarc.status'
AUTHOR = 'NullArc Contributors'
REPOSITORY = 'AgnoyZ/nullarc'
UPSTREAM_AUTHOR = 'yzddmr6'
UPSTREAM_REPOSITORY = 'yzddmr6/ErhaiStatus'
UPSTREAM_COMMIT = 'f8a592f925c4b17701b66b7a0e8b21e913e82e07'
MIN_MACOS = '14.0'
LANGUAGES = ('en', 'zh-Hans')
SOURCES = ('Registry', 'Prefs', 'Profile', 'SystemMetrics', 'Controls', 'BootSwitch', 'UpdateChecker', 'MenuBarRenderer',
           'StatusPopoverView', 'main')
FRAMEWORKS = ('AppKit', 'Foundation', 'CoreFoundation', 'CoreGraphics', 'QuartzCore', 'CoreServices',
              'ApplicationServices', 'IOKit', 'ServiceManagement', 'SystemConfiguration')


def xcrun(*args):
    return subprocess.run(['xcrun', *args], capture_output=True, text=True, check=True).stdout.strip()


def tool(name, env_name):
    """Return the tool from the environment, else discover it with xcrun (with /usr/bin fallbacks)."""
    value = os.environ.get(env_name)
    if value:
        return value
    try:
        if name == 'SDK':
            return xcrun('--sdk', 'macosx', '--show-sdk-path')
        if name == 'CC':
            return xcrun('-f', 'clang')
        if name == 'LD':
            return xcrun('-f', 'ld')
        if name == 'LIPO':
            return xcrun('-f', 'lipo')
    except (OSError, subprocess.CalledProcessError):
        pass
    return shutil.which({'SDK': '', 'CC': 'clang', 'LD': 'ld', 'LIPO': 'lipo'}.get(name, name)) or name


def default_archs():
    machine = platform.machine() or 'x86_64'
    return 'arm64' if machine == 'arm64' else 'x86_64'


def revision():
    """The version when HEAD is tagged vX.Y.Z, else empty, and HEAD's commit."""
    def git(*args):
        result = subprocess.run(['git', '-C', str(ROOT), *args], capture_output=True, text=True)
        return result.stdout.strip() if result.returncode == 0 else ''
    tags = git('tag', '--points-at', 'HEAD', '--list', 'v*').split()
    version = next((t[1:] for t in tags if re.fullmatch(r'v\d+\.\d+\.\d+', t)), '')
    return version, git('rev-parse', '--short=7', 'HEAD')


def info_plist(version, commit):
    info = {
        'CFBundleIdentifier': IDENTIFIER,
        'CFBundleExecutable': NAME,
        'CFBundleName': NAME,
        'CFBundleDisplayName': NAME,
        'CFBundlePackageType': 'APPL',
        'CFBundleIconFile': 'AppIcon',
        'CFBundleDevelopmentRegion': 'en',
        'CFBundleLocalizations': list(LANGUAGES),
        'LSMinimumSystemVersion': MIN_MACOS,
        'LSUIElement': True,
        'NSHighResolutionCapable': True,
        'NSHumanReadableCopyright': (
            f'Copyright © 2026 {AUTHOR} · based on ErhaiStatus © 2026 {UPSTREAM_AUTHOR} and contributors '
            f'(BSD-2-Clause-Patent) · github.com/{REPOSITORY}'
        ),
        'NSAppleEventsUsageDescription': 'Restart the computer through loginwindow into the operating system you chose.',
        'NullArcStatusAuthor': AUTHOR,
        'NullArcStatusRepository': REPOSITORY,
        'NullArcStatusUpstreamAuthor': UPSTREAM_AUTHOR,
        'NullArcStatusUpstreamRepository': UPSTREAM_REPOSITORY,
        'NullArcStatusUpstreamCommit': UPSTREAM_COMMIT,
        # Kept for compatibility with the ErhaiStatus sources this app was ported from.
        'ErhaiStatusAuthor': UPSTREAM_AUTHOR,
        'ErhaiStatusRepository': UPSTREAM_REPOSITORY,
    }
    # A release has a version; a development build has only the commit.
    if version:
        info['CFBundleShortVersionString'] = info['CFBundleVersion'] = version
    if commit:
        info['NullArcStatusCommit'] = commit
        info['ErhaiStatusCommit'] = commit
    return info


def sign_app(app, entitlements):
    """Sign with SIGNER (rcodesign, for cross-compilation) when set, else ad-hoc with macOS codesign."""
    signer = os.environ.get('SIGNER')
    if signer:
        sign = [*shlex.split(signer), 'sign', '--config-file', '/dev/null']
        if entitlements:
            sign += ['--entitlements-xml-file', str(entitlements)]
        subprocess.run([*sign, str(app)], check=True)
        return
    codesign = shutil.which('codesign') or 'codesign'
    cmd = [codesign, '--force', '--sign', '-', '--timestamp=none']
    if entitlements:
        cmd += ['--entitlements', str(entitlements)]
    subprocess.run([*cmd, str(app)], check=True)


def build(output, entitlements=None):
    sdk = tool('SDK', 'SDK')
    cc = tool('CC', 'CC')
    ld = tool('LD', 'LD')
    archs = os.environ.get('ARCHS', default_archs()).split()
    sdk_version = json.loads((Path(sdk) / 'SDKSettings.json').read_text())['Version']
    output = Path(output).resolve()
    app = output / f'{NAME}.app'
    shutil.rmtree(app, ignore_errors=True)
    contents = app / 'Contents'
    (contents / 'MacOS').mkdir(parents=True)

    binaries = []
    for arch in archs:
        objects = output / 'obj' / arch
        objects.mkdir(parents=True, exist_ok=True)
        for name in SOURCES:
            subprocess.run([cc, '-target', f'{arch}-apple-macos{MIN_MACOS}', '-isysroot', sdk, '-Wall', '-Wextra',
                            '-Werror', '-O2', '-fobjc-arc', '-fblocks', '-I', str(ROOT / 'src'),
                            '-c', str(ROOT / 'src' / f'{name}.m'), '-o', str(objects / f'{name}.o')], check=True)
        binaries.append(objects / NAME)
        subprocess.run([ld, '-arch', arch, '-platform_version', 'macos', MIN_MACOS, sdk_version, '-syslibroot', sdk,
                        '-o', str(binaries[-1]), *(str(objects / f'{name}.o') for name in SOURCES),
                        *(v for f in FRAMEWORKS for v in ('-framework', f)), '-lobjc', '-lSystem'], check=True)
    binary = contents / 'MacOS' / NAME
    if len(binaries) == 1:
        shutil.copyfile(binaries[0], binary)
    else:
        subprocess.run([tool('LIPO', 'LIPO'), '-create', *map(str, binaries), '-output', str(binary)], check=True)
    binary.chmod(0o755)

    (contents / 'Info.plist').write_bytes(plistlib.dumps(info_plist(*revision())))
    resources = contents / 'Resources'
    resources.mkdir()
    shutil.copyfile(ROOT / 'resources/AppIcon.icns', resources / 'AppIcon.icns')
    for lang in LANGUAGES:
        shutil.copytree(ROOT / f'resources/{lang}.lproj', resources / f'{lang}.lproj', copy_function=shutil.copyfile)
    shutil.copytree(ROOT / 'resources/profiles', resources / 'profiles', copy_function=shutil.copyfile)
    shutil.copyfile(ROOT / 'LICENSE', resources / 'LICENSE')
    shutil.copyfile(ROOT / 'NOTICE', resources / 'NOTICE')

    sign_app(app, entitlements)
    return app


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument('output', type=Path, help='the directory to write NullArcStatus.app into')
    parser.add_argument('--entitlements', type=Path, help='entitlements plist to sign the app with')
    args = parser.parse_args()
    print(build(args.output, args.entitlements))
