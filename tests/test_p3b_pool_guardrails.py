import pathlib, subprocess, tempfile
root = pathlib.Path(__file__).resolve().parents[1]
sources = ['tests/test_p3b_pool_guardrails.c', 'src/nmplugin/nvmtl_native_heap.c', 'src/nmplugin/nvmtl_native_cmdsched.c', 'src/nmplugin/nvmtl_native_device.c']
with tempfile.TemporaryDirectory() as d:
    out = pathlib.Path(d) / 'p3b'
    base = ['clang', '-std=c11', '-O2', '-Wall', '-Wextra', '-Werror', '-Isrc/nmplugin'] + sources
    subprocess.run(base + ['-o', str(out)], cwd=root, check=True)
    subprocess.run([str(out)], cwd=root, check=True)
    asan = pathlib.Path(d) / 'p3b-asan'
    subprocess.run(['clang', '-std=c11', '-O1', '-g', '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-Isrc/nmplugin'] + sources + ['-o', str(asan)], cwd=root, check=True)
    subprocess.run([str(asan)], cwd=root, check=True, env={**__import__('os').environ, 'ASAN_OPTIONS': 'detect_leaks=0'})
    h = subprocess.run(['clang', '-H', '-fsyntax-only', '-std=c11', '-Isrc/nmplugin', 'src/nmplugin/nvmtl_native_heap.c', 'src/nmplugin/nvmtl_native_cmdsched.c', 'src/nmplugin/nvmtl_native_device.c'], cwd=root, check=True, text=True, capture_output=True)
    forbidden = ('llvm', 'vulkan', 'radv', 'turnip', 'metal2vulkan')
    bad = [line for line in h.stderr.lower().splitlines() if any(word in line for word in forbidden)]
    if bad:
        raise SystemExit('forbidden headers: ' + '\n'.join(bad))
