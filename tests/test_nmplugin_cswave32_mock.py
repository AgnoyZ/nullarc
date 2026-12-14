#!/usr/bin/env python3
"""Prove, offline under the mock RADV, that RADV_PERFTEST=cswave32 makes ACO compile a REAL neural-network
kernel for wave32 even where the plugin cannot legally send its Vulkan requiredSubgroupSize=32 pin.

Why this matters. nvmtl_wave_pin only sends a W32 pin for a threadgroup that is a whole number of 32-wide subgroups;
for 48 x 1 x 1 or 80 x 1 x 1 it sends nothing and ACO chooses wave64 on gfx1103, which is what hangs RDNA3 for Apple's
neural-network kernels. The belt-and-suspenders in nvmtl_vk.c sets RADV_PERFTEST=cswave32 in the environment
before RADV is dlopen'ed, and cswave32 makes ACO compile every compute shader for wave32 instead.

What this test does. It takes one REAL air.simdgroup.barrier kernel, cnnConvArray_32x32_64 from Apple's
MPSNeuralNetwork.framework default.metallib - the kernel the live Preview verification hit - translates it to SPIR-V
with the plugin's own reader and the bundle's translator 2.4.1 (CPU only), and compiles it under
RADV_DARWIN_MOCK=1 RADV_DARWIN_CANNED=phoenix with production's descriptor set layouts and 4 specialization constants
(aco_compile, from Phase A). The wave size is decided by ACO's stable ISA Hash: the perftest build's hash must equal
the hash of a build with a raw-forced requiredSubgroupSize=32 (NVMTL_RAW_PIN=1: the request is sent unconditionally,
which this RADV accepts), at 64 x 1 x 1 AND 48 x 1 x 1 AND 80 x 1 x 1. Every run must report
"mock client closed: 0 submits, 0 seqs": no GPU is opened, no command is submitted.

The whole run is skipped unless the two live inputs are readable: the live RADV
(/Library/GPUBundles/nvmtl/libvulkan_radeon.dylib) and the live NVMTLDriver bundle. Nothing here touches the GPU.
"""
import os
from pathlib import Path
import shutil
import struct
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
RADV = Path('/Library/GPUBundles/nvmtl/libvulkan_radeon.dylib')
# the plugin's translator 2.4.1 and AIR reader. The staged Phase B/C bundle is byte-identical to the live bundle and is
# readable without SIP; it is preferred, the live bundle is the fallback.
STAGE_BUNDLE = Path.home() / ('.orca/bots/antigravity/backups/nullarc-efi-pre-nc-20261130/phase-b-candidate/'
                              'NVMTLDriver.bundle/Contents/MacOS')
LIVE_BUNDLE = Path('/System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU/NVMTLDriver.bundle/Contents/MacOS')
BUNDLE = STAGE_BUNDLE if (STAGE_BUNDLE / 'air-runtime/libLLVM.dylib').is_file() else LIVE_BUNDLE
METALLIB = Path('/System/Library/Frameworks/MetalPerformanceShaders.framework/Versions/A/Frameworks/'
                'MPSNeuralNetwork.framework/Versions/A/Resources/default.metallib')
VK = Path.home() / 'gpu/Vulkan-Headers/include'
PHASE_A = Path.home() / ('.orca/bots/antigravity/backups/nullarc-efi-pre-nc-20261130/'
                         'phase-c-permanent/evidence/aco_compile.c')
TOKEN = 'cswave32'
KERNEL = 'cnnConvArray_32x32_64'       # a real air.simdgroup.barrier kernel of MPSNeuralNetwork

HAVE = RADV.is_file() and (BUNDLE / 'libnvmtl_translate.dylib').is_file() and METALLIB.is_file() \
    and (VK / 'vulkan/vulkan_core.h').is_file() and PHASE_A.is_file()


def compile(src: Path, out: Path, *extra):
    cmd = ['xcrun', 'clang', '-arch', 'x86_64', '-std=c11', '-O1', f'-I{VK}', '-o', str(out), str(src), '-ldl', *extra]
    subprocess.run(cmd, check=True, capture_output=True)


@unittest.skipUnless(HAVE, 'needs the live RADV, the live NVMTLDriver bundle, MPSNeuralNetwork and the Phase A harness')
class Cswave32Proof(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.d = tempfile.TemporaryDirectory()
        d = Path(cls.d.name)
        cls.aco = d / 'aco_compile'
        compile(PHASE_A, cls.aco)
        # the plugin's own reader + the bundle's translator, resolved from the harness binary's directory (dladdr)
        mac = d / 'MacOS'; mac.mkdir()
        shutil.copy(BUNDLE / 'libnvmtl_translate.dylib', mac)
        shutil.copytree(BUNDLE / 'air-runtime', mac / 'air-runtime')
        (d / 'pc_xlate.m').write_text(r'''
#include "NVMTLDevice.m"
int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc != 5) return 2;
        NSData *lib = [NSData dataWithContentsOfFile:[NSString stringWithUTF8String:argv[2]]];
        if (!lib) return 1;
        NSRegularExpression *re = [NSRegularExpression regularExpressionWithPattern:[NSString stringWithUTF8String:argv[3]] options:0 error:NULL];
        NSDictionary *stages = nil, *airs = nil;
        nvmtl_translate_metallib_k(lib, nil, &stages, &airs);          /* index only: the AIR text per function */
        NSUInteger n = 0;
        for (NSString *name in airs) {
            if ([re firstMatchInString:name options:0 range:NSMakeRange(0, name.length)] == nil) continue;
            NSString *err = nil;
            NSData *spv = nvmtl_translate_with_fc(airs[name], stages[name] ?: @"kernel", NULL, NULL, NULL, 0, &err);
            if (!spv) continue;
            [spv writeToFile:[[NSString stringWithUTF8String:argv[4]] stringByAppendingPathComponent:[name stringByAppendingPathExtension:@"spv"]] atomically:YES];
            n++;
        }
        return n ? 0 : 1;
    }
}
''')
        xlate = mac / 'pc_xlate'
        cmd = ['xcrun', 'clang', '-arch', 'x86_64', '-fobjc-arc', '-O1', '-Wno-protocol', '-Wno-incomplete-implementation',
               f'-I{VK}', f'-I{ROOT / "src/nmplugin"}', '-o', str(xlate), str(d / 'pc_xlate.m'),
               '-framework', 'CoreFoundation', '-framework', 'Foundation', '-framework', 'IOKit', '-framework', 'IOSurface', '-framework', 'Metal']
        subprocess.run(cmd, check=True, capture_output=True)
        (d / 'spv').mkdir()
        env = dict(os.environ, NVMTL_IDXCACHE_OFF='1', NVMTL_AIRCACHE=str(d / 'aircache'), NVMTL_LOG_PATH=str(d / 'xlate.log'))
        subprocess.run([str(xlate), 'MacOS', str(METALLIB), KERNEL + '$', str(d / 'spv')], env=env, check=True, capture_output=True)
        cls.spv = d / 'spv' / f'{KERNEL}.spv'

    @classmethod
    def tearDownClass(cls):
        cls.d.cleanup()

    def run_aco(self, x, mode, perftest=None, raw=False):
        env = dict(os.environ, RADV_DARWIN_MOCK='1', RADV_DARWIN_CANNED='phoenix', RADV_DARWIN_MOCK_PROFILE='',
                   MESA_SHADER_CACHE_DISABLE='true')
        env.pop('RADV_PERFTEST', None)
        if perftest: env['RADV_PERFTEST'] = perftest
        if raw: env['NVMTL_RAW_PIN'] = '1'
        p = subprocess.run([str(self.aco), str(RADV), str(self.spv), str(x), '1', '1', mode], env=env,
                           capture_output=True, text=True, timeout=600)
        self.assertEqual(p.returncode, 0, p.stderr)
        # the one safety property of every run: the mock kext, and nothing was submitted
        self.assertIn('mock client closed: 0 submits, 0 seqs', p.stderr)
        r, st = None, {}
        for line in p.stdout.splitlines():
            f = line.split('\t')
            if f[0] == 'R': r = f
            elif f[0] == 'S' and f[1] == '0' and len(f) > 3: st[f[2]] = f[3]
        self.assertEqual(r[5], 'ok')
        return int(r[7]), st['Hash'], int(st['Instructions'])

    def test_kernel_is_a_real_simdgroup_barrier_kernel(self):
        w = struct.unpack(f'<{self.spv.stat().st_size // 4}I', self.spv.read_bytes())
        self.assertEqual(w[0], 0x07230203, 'SPIR-V magic')
        i, ops, specs = 5, {}, 0
        while i < len(w):
            wc, op = w[i] >> 16, w[i] & 0xffff
            self.assertTrue(wc); ops[op] = ops.get(op, 0) + 1
            if op in (48, 49, 50, 51, 52): specs += 1
            i += wc
        self.assertGreaterEqual(ops.get(224, 0), 1, 'the simdgroup barriers lower to OpControlBarrier')
        self.assertEqual(specs, 4, 'the 4 specialization constants production passes (tg x, y, z + linearize)')

    def test_cswave32_gives_the_exact_w32_isa_where_the_pin_cannot_be_sent(self):
        """48 x 1 x 1 and 80 x 1 x 1: not a whole number of 32-wide subgroups, so nvmtl_wave_pin sends nothing (the
        spec-legal build is wave64); the perftest alone must produce the byte-identical W32 code."""
        for x in (48, 80):
            with self.subTest(threadgroup=f'{x}x1x1'):
                pin_auto, h_auto, _ = self.run_aco(x, 'auto')
                pin_legal, h_legal, _ = self.run_aco(x, 'w32f')             # what the plugin does today
                pin_cs, h_cs, _ = self.run_aco(x, 'auto', perftest=TOKEN)   # the belt-and-suspenders
                _, h_w64, _ = self.run_aco(x, 'w64', raw=True)
                _, h_w32, _ = self.run_aco(x, 'w32f', raw=True)             # sent unconditionally: the true W32 build
                self.assertEqual((pin_auto, pin_legal), (0, 0))
                self.assertEqual(h_auto, h_w64, 'without the pin the kernel is wave64 - the gap')
                self.assertEqual(h_legal, h_w64, 'the plugin today cannot pin this threadgroup: it is wave64')
                self.assertEqual(pin_cs, 0, 'cswave32 is not a Vulkan pin')
                self.assertNotEqual(h_cs, h_w64)
                self.assertEqual(h_cs, h_w32, 'the perftest build IS the W32 build: identical ISA hash')

    def test_cswave32_matches_the_spec_legal_pin_at_64_and_leaves_32_alone(self):
        _, h_auto, _ = self.run_aco(64, 'auto')
        pin_legal, h_legal, _ = self.run_aco(64, 'w32f')
        pin_cs, h_cs, _ = self.run_aco(64, 'auto', perftest=TOKEN)
        self.assertEqual(pin_legal, 1)                                      # the plugin's pin is sent
        self.assertNotEqual(h_auto, h_legal)                                # ... and changes the code
        self.assertEqual((pin_cs, h_cs), (0, h_legal), 'same code as the spec-legal pin, by a different route')
        self.assertEqual(self.run_aco(32, 'auto')[1], self.run_aco(32, 'auto', perftest=TOKEN)[1], '32 x 1 x 1 is already W32')

    def test_an_explicit_w64_pin_beats_the_perftest(self):
        """cswave32 is a DEFAULT wave size, never an override: a pipeline that asks for wave64 still gets it."""
        _, h_cs64, _ = self.run_aco(64, 'w64', perftest=TOKEN)
        self.assertEqual(h_cs64, self.run_aco(64, 'w64')[1])


if __name__ == '__main__':
    unittest.main()
