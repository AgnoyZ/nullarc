#!/usr/bin/env python3
"""Compile hand-authored QuartzCore-shaped IR through the real Stage 3 dylib."""
# SPDX-License-Identifier: MIT

import argparse
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]

# A separate process distinguishes an ABI refusal from a signal. The runner
# and dylib are both instrumented when --asan is supplied.
RUNNER = r"""
#include "nvmtl_air_nir_abi.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int valid_isa(const uint8_t *isa, size_t bytes)
{
    uint32_t last;
    if (!isa || bytes == 0 || bytes % 4)
        return 0;
    memcpy(&last, isa + bytes - sizeof(last), sizeof(last));
    return last == 0xBFB00000u;  /* GFX11 s_endpgm */
}

int main(int argc, char **argv)
{
    char text[32768];
    size_t len = fread(text, 1, sizeof(text), stdin);
    if (argc != 2 || ferror(stdin) || len == sizeof(text))
        return 2;
    text[len] = 0;
    unsigned stage = (unsigned)atoi(argv[1]);
    if (stage == NULLARC_AIR_NIR_STAGE_COMPUTE) {
        nullarc_air_nir_opts opts = {sizeof(opts), stage, 32, {32, 1, 1}, 0};
        nullarc_air_nir_result out;
        int rc = nullarc_air_nir_compile(text, &opts, &out);
        printf("status=%d isa=%zu wave=%u buffers=%u endpgm=%d\n", rc, out.isa_bytes,
               out.wave_size, out.n_buffers, valid_isa(out.isa, out.isa_bytes));
        puts(out.diagnostic);
        nullarc_air_nir_result_free(&out);
        return rc ? 1 : 0;
    }
    nullarc_air_nir_graphics_opts_t opts = {sizeof(opts), stage, 32, 0};
    nullarc_air_nir_graphics_result_t out;
    int rc = nullarc_air_nir_compile_graphics(text, &opts, &out);
    printf("status=%d isa=%zu wave=%u endpgm=%d stage=%u reason=%u outputs=%u "
           "params=%u vs_config=%u pos_format=%u vs_control=%u colors=%u buffers=%u\n",
           rc, out.isa_bytes, out.wave_size, valid_isa(out.isa, out.isa_bytes), out.stage, out.reason,
           out.num_outputs, out.vs_param_exports, out.spi_vs_out_config, out.spi_shader_pos_format,
           out.pa_cl_vs_out_cntl, out.cb_shader_mask, out.n_buffers);
    puts(out.diagnostic);
    nullarc_air_nir_free_graphics_result(&out);
    return rc ? 1 : 0;
}
"""


def buffer_metadata(index, name, space, access, type_name, size):
    return (f'!{{i32 {index}, !"air.buffer", !"air.location_index", i32 {index}, i32 1, '
            f'!"air.{access}", !"air.address_space", i32 {space}, !"air.arg_type_size", i32 {size}, '
            f'!"air.arg_type_name", !"{type_name}", !"air.arg_name", !"{name}"}}')


def module(stage, signature, body, outputs, inputs):
    nodes = [f'!air.{stage} = !{{!0}}', '!0 = !{ptr @shader, !1, !2}', '', '']
    for i, group in enumerate((outputs, inputs), 1):
        first = len(nodes) - 1
        refs = ', '.join(f'!{n}' for n in range(first, first + len(group)))
        nodes[i + 1] = f'!{i} = !{{{refs}}}'
        nodes.extend(f'!{n} = {md}' for n, md in enumerate(group, first))
    return f'define {signature} {{\n{body}\n}}\n' + '\n'.join(nodes) + '\n'


def compute(body, input_space=1):
    return module('kernel', f'void @shader(ptr addrspace({input_space}) %in, ptr addrspace(1) %out)',
                  body, [], [buffer_metadata(0, 'in', input_space, 'read', 'uint', 4),
                             buffer_metadata(1, 'out', 1, 'write', 'uint', 4)])


def switch_phi(arms, incoming=None, *, repeated_edge=False):
    # The last case and default target join directly. The other arms produce
    # runtime values in distinct predecessors.
    branches = [f'arm{i}' for i in range(arms - (2 if repeated_edge else 1))]
    targets = [*branches, 'join'] if repeated_edge else branches
    cases = '\n'.join(f'    i32 {i}, label %{label}' for i, label in enumerate(targets))
    blocks = '\n'.join(f'{label}:\n  %r{i} = add i32 %key, {i + 10}\n  br label %join'
                       for i, label in enumerate(branches))
    sources = [f'[ %r{i}, %{label} ]' for i, label in enumerate(branches)]
    sources.extend(['[ 7, %entry ]'] * (2 if repeated_edge else 1))
    phi = ', '.join(sources if incoming is None else incoming(sources))
    return compute(f'''entry:
  %key = load i32, ptr addrspace(1) %in, align 4
  switch i32 %key, label %join [
{cases}
  ]
{blocks}
join:
  %result = phi i32 {phi}
  store i32 %result, ptr addrspace(1) %out, align 4
  ret void''')


BITCAST = compute('''entry:
  %ptr = bitcast ptr addrspace(1) %in to ptr addrspace(1)
  %value = load float, ptr addrspace(1) %ptr, align 4
  %bits = bitcast float %value to i32
  %lanes = bitcast i32 %bits to <4 x i8>
  %swapped = shufflevector <4 x i8> %lanes, <4 x i8> poison, <4 x i32> <i32 3, i32 2, i32 1, i32 0>
  %packed = bitcast <4 x i8> %swapped to i32
  %fp = bitcast i32 %packed to float
  store float %fp, ptr addrspace(1) %out, align 4
  ret void''')


def half_load(space, components):
    narrow = 'half' if components == 1 else f'<{components} x half>'
    wide = 'float' if components == 1 else f'<{components} x float>'
    return compute(f'''entry:
  %narrow = load {narrow}, ptr addrspace({space}) %in, align 2
  %wide = fpext {narrow} %narrow to {wide}
  store {wide} %wide, ptr addrspace(1) %out, align 4
  ret void''', input_space=space)


SELECT = module('fragment', '<4 x float> @shader(<4 x float> addrspace(2)* %a, '
                '<4 x float> addrspace(2)* %b, <4 x float> %pos)', '''entry:
  %x = extractelement <4 x float> %pos, i32 0
  %cond = fcmp ogt float %x, 1.0
  %p = select i1 %cond, <4 x float> addrspace(2)* %a, <4 x float> addrspace(2)* %b
  %v = load <4 x float>, <4 x float> addrspace(2)* %p, align 16
  %r = shufflevector <4 x float> %v, <4 x float> <float 0.0, float 0.25, float 0.5, float 1.0>, <4 x i32> <i32 0, i32 1, i32 6, i32 7>
  ret <4 x float> %r''', ['!{!"air.render_target", i32 0, !"air.arg_type_name", !"float4"}'],
                [buffer_metadata(0, 'a', 2, 'read', 'float4', 16),
                 buffer_metadata(1, 'b', 2, 'read', 'float4', 16),
                 '!{i32 2, !"air.position", !"air.arg_type_name", !"float4", !"air.arg_name", !"pos"}'])


def packed_vertex(count, third_type='<4 x float>'):
    types = ['<4 x float>', 'float', third_type] + ['<4 x float>'] * (count - 3)
    packed = '<{ ' + ', '.join(types) + ' }>'
    body = ['entry:', '  %pos = load <4 x float>, ptr addrspace(2) %in, align 16',
            '  %size = extractelement <4 x float> %pos, i32 0']
    outputs = []
    for i, ty in enumerate(types):
        previous = 'undef' if i == 0 else f'%r{i - 1}'
        val = '%pos' if ty == '<4 x float>' else '%size' if ty == 'float' else 'undef'
        body.append(f'  %r{i} = insertvalue {packed} {previous}, {ty} {val}, {i}')
        kind = ('position', 'point_size')[i] if i < 2 else 'vertex_output'
        type_name = 'float' if ty == 'float' else 'float4'
        outputs.append(f'!{{!"air.{kind}", !"air.arg_type_name", !"{type_name}", !"air.arg_name", !"o{i}"}}')
    body.append(f'  ret {packed} %r{count - 1}')
    return module('vertex', f'{packed} @shader(ptr addrspace(2) %in)', '\n'.join(body), outputs,
                  [buffer_metadata(0, 'in', 2, 'read', 'float4', 16)])


def cases():
    for arms in range(3, 17):
        yield f'switch/phi {arms} arms', 1, switch_phi(arms), {'buffers': 2}
    yield 'switch/phi repeated target', 1, switch_phi(5, repeated_edge=True), {'buffers': 2}
    yield 'numeric and pointer bitcast', 1, BITCAST, {'buffers': 2}
    for space in (1, 2):
        for width in (1, 2, 3, 4):
            yield f'half load addrspace({space}) width {width}', 1, half_load(space, width), {'buffers': 2}
    yield 'pointer select and constant shuffle', 3, SELECT, {'stage': 3, 'outputs': 1, 'colors': 15, 'buffers': 2}
    for fields in (13, 16):
        yield f'vertex packed {fields} fields', 2, packed_vertex(fields), {
            'stage': 2, 'outputs': fields, 'params': fields - 2, 'pos_format': 0x44,
            'vs_config': (fields - 3) << 1, 'buffers': 1,
        }
    yield 'width-changing bitcast', 1, BITCAST.replace('float %value to i32', 'float %value to i64'), 'total width'
    yield 'cross-address-space bitcast', 1, BITCAST.replace('to ptr addrspace(1)', 'to ptr addrspace(2)'), 'same address space'
    yield 'malformed address space', 1, BITCAST.replace('to ptr addrspace(1)', 'to ptr addrspace(1x)'), 'address space'
    yield 'unsupported address space', 1, BITCAST.replace('to ptr addrspace(1)', 'to ptr addrspace(7)'), 'address space'
    yield '17-field packed return', 2, packed_vertex(17), 'more than 16 fields'
    yield 'nested packed return', 2, packed_vertex(13, '{ float, float }'), 'packed struct field'
    yield 'wide half load', 1, half_load(1, 8), 'half vector loads'
    yield 'even phi with missing CFG edge', 1, switch_phi(5, lambda src: src[:-1]), 'incoming CFG edges'
    yield 'phi with conflicting duplicate edge values', 1, switch_phi(
        5, lambda src: src[:-1] + ['[ 8, %entry ]'], repeated_edge=True), 'different values'
    yield 'phi with non-dominating incoming value', 1, switch_phi(
        5, lambda src: src[:-1] + ['[ %r0, %entry ]']), 'does not dominate'
    yield 'phi with trailing garbage', 1, switch_phi(3, lambda src: src + ['junk']), 'opening a phi source'
    yield 'cross-address-space pointer select', 3, SELECT.replace('addrspace(2)* %b\n', 'addrspace(1)* %b\n'), 'same address space'
    yield 'malformed shuffle mask', 3, SELECT.replace('i32 6, i32 7>', 'i32 6>'), 'elements, expected 4'


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--asan', action='store_true')
    args = parser.parse_args()
    env = os.environ.copy()
    env.setdefault('MESA_DIR', str(Path.home() / 'gpu/stage3-phase0/mesa-min'))
    env.setdefault('MESA_BUILD', str(Path(env['MESA_DIR']) / 'build'))
    env['ASAN_OPTIONS'] = 'detect_leaks=0'
    env.pop('NVMTL_AIR_GRAPHICS_COMPILER', None)
    env.pop('SANITIZER', None)
    flags = ['-fsanitize=address', '-fno-omit-frame-pointer'] if args.asan else []
    if flags:
        env['SANITIZER'] = ' '.join(flags)
    with tempfile.TemporaryDirectory(prefix='track-g20-nir-') as temporary:
        tmp = Path(temporary)
        dylib = tmp / 'libnullarc_air_nir.dylib'
        build = ROOT / 'tools/stage3_air_nir_poc/build_dylib.sh'
        subprocess.run(['sh', str(build), str(dylib)], env=env, check=True)
        source = tmp / 'compile.c'
        source.write_text(RUNNER, encoding='utf-8')
        runner = tmp / 'compile'
        subprocess.run(['cc', '-std=c11', '-Wall', '-Wextra', '-Werror', *flags,
                        '-I', str(ROOT / 'src/nmplugin'), str(source), str(dylib),
                        '-Wl,-rpath,' + str(tmp), '-o', str(runner)], env=env, check=True)
        count = 0
        for name, stage, ir, expected in cases():
            proc = subprocess.run([str(runner), str(stage)], input=ir, capture_output=True,
                                  text=True, env=env, timeout=60)
            evidence = f'{name} (exit {proc.returncode})\n{proc.stdout}{proc.stderr}'
            assert not proc.stderr, evidence
            lines = proc.stdout.splitlines()
            assert lines, evidence
            stats = {key: int(value) for key, value in (part.split('=') for part in lines[0].split())}
            if isinstance(expected, str):
                assert proc.returncode == 1 and stats['status'] < 0 and stats['isa'] == 0, evidence
                assert expected in '\n'.join(lines[1:]), evidence
            else:
                assert proc.returncode == 0 and stats['status'] == 0 and stats['isa'] > 0, evidence
                assert stats['wave'] == 32 and stats['endpgm'] == 1, evidence
                for key, value in expected.items():
                    assert stats[key] == value, evidence
                if stage == 2:
                    assert stats['vs_control'] & (1 << 16), evidence  # USE_VTX_POINT_SIZE
            print(f'PASS {name}', flush=True)
            count += 1
    print(f'{count} Stage 3 cases passed' + (' with ASan' if args.asan else ''))


if __name__ == '__main__':
    main()
