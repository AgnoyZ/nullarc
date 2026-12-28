import pathlib, subprocess, tempfile
root=pathlib.Path(__file__).resolve().parents[1]
with tempfile.TemporaryDirectory() as d:
    out=pathlib.Path(d)/'p3b'
    cmd=['clang','-std=c11','-O2','-Wall','-Wextra','-Werror','-Isrc/nmplugin','tests/test_p3b_pool_guardrails.c','src/nmplugin/nvmtl_native_heap.c','src/nmplugin/nvmtl_native_cmdsched.c','src/nmplugin/nvmtl_native_device.c','-o',str(out)]
    subprocess.run(cmd,cwd=root,check=True)
    subprocess.run([str(out)],cwd=root,check=True)
    subprocess.run(['clang','-H','-fsyntax-only','-std=c11','-Isrc/nmplugin','src/nmplugin/nvmtl_native_heap.c','src/nmplugin/nvmtl_native_cmdsched.c'],cwd=root,check=True,stderr=subprocess.PIPE)
