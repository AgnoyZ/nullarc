#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""build34 VCN power candidate: the exact two-line kext change that lets the SMU mailbox take PowerUpVcn.

Nothing here edits the baseline. `candidate_source()` is a deterministic, hash-pinned transform of the exact build34
`PhxBringup.cpp` and `PhxNativeABI.h`; a candidate is only produced from that baseline and refuses any other input.
It never builds, installs or loads a kext and touches no hardware.

Why: smu_v13_0_4_ppsmc.h says "PPSMC_MSG_PowerUpVcn 0x07: Power up VCN; VCN is power gated by default". Linux sends it
in smu_hw_init() (amdgpu_smu.c) on the APU path, unconditionally, as the line after the EnableGfxImu this Mac's boot
already sends. PhxBringup's debug SMU selector is an allow-list without it and bringup5.sh has no such step, so the
message never went out. Every VCN register on this Mac read 0xffffffff (docs/BUILD34-VIDEO-DECODE.md, 2026-11-28),
which is what a gated block is expected to read like; that expectation is this candidate's untested hypothesis.
"""

import hashlib

DRIVER = 'src/phxbringup/PhxBringup.cpp'
ABI = 'src/phxbringup/PhxNativeABI.h'
BASELINE = {
    DRIVER: '81f45aa2e8166bc6ebed4106129bebebfd70f9b4bbea6dbe389be46263e3c699',
}

ABI_ANCHOR = '#define PHX_PPSMC_GetGfxclkFrequency   0x17u\n'
ABI_INSERT = (
    '#define PHX_PPSMC_PowerDownVcn         0x06u  /* smu_v13_0_4_ppsmc.h: power gate VCN; arg = inst << 16 */\n'
    '#define PHX_PPSMC_PowerUpVcn           0x07u  /* smu_v13_0_4_ppsmc.h: "Power up VCN; VCN is power gated by '
    'default"; Linux sends it before the first VCN register access */\n')
DRIVER_ANCHOR = '    case PHX_PPSMC_SetSoftMaxSocclkByFreq:\n        break;\n    default:\n        return kIOReturnNotPermitted;\n'
DRIVER_INSERT = ('    case PHX_PPSMC_SetSoftMaxSocclkByFreq:\n'
                 '    case PHX_PPSMC_PowerUpVcn:\n'
                 '    case PHX_PPSMC_PowerDownVcn:\n'
                 '        break;\n'
                 '    default:\n'
                 '        return kIOReturnNotPermitted;\n')


def sha(data):
    return hashlib.sha256(data).hexdigest()


def _once(source, old, new, what):
    if source.count(old) != 1:
        raise ValueError('build34 VCN power candidate anchor drift: ' + what)
    return source.replace(old, new, 1)


def candidate_driver(source):
    """The exact build34 driver plus the two allow-list rows; any other input is refused."""
    if sha(source) != BASELINE[DRIVER]:
        raise ValueError('PhxBringup.cpp SHA-256 mismatch; expected exact build34 baseline')
    return _once(source.decode(), DRIVER_ANCHOR, DRIVER_INSERT, 'doDbgSmu allow-list').encode()


def candidate_abi(source):
    """PhxNativeABI.h plus the two message ids, inserted in id order right before GetGfxclkFrequency (0x17)."""
    return _once(source.decode(), ABI_ANCHOR, ABI_INSERT + ABI_ANCHOR, 'PPSMC message id block').encode()


def candidate_sources(driver, abi):
    return {DRIVER: candidate_driver(driver), ABI: candidate_abi(abi)}
