#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
from pathlib import Path
import subprocess, tempfile, os, sys
ROOT=Path(__file__).resolve().parents[1]
SOURCES=['src/nmplugin/nvmtl_air_compute_capture.c','src/nmplugin/nvmtl_air_nir_loader.c','src/nmplugin/nvmtl_pm4_compute.c','src/nmplugin/nvmtl_native_compute.c','src/nmplugin/nvmtl_native_render_g2_runtime.c','src/nmplugin/nvmtl_g2_pipeline_shape.c','src/nmplugin/nvmtl_g2_backend_ops.c','src/nmplugin/nvmtl_g2_runtime_adapter.c','src/nmplugin/nvmtl_g2_shape_fb_map.c']
def main():
    cc=os.environ.get('CC','clang')
    with tempfile.TemporaryDirectory(prefix='p2a-store-') as td:
        exe=Path(td)/'p2a'
        cmd=[cc,'-std=c11','-O2','-Wall','-Wextra','-Werror','-Isrc/nmplugin','tests/test_p2a_safe_buffer_store.c',*SOURCES,'-Wl,-dead_strip','-o',str(exe)]
        p=subprocess.run(cmd,cwd=ROOT,text=True,stdout=subprocess.PIPE,stderr=subprocess.STDOUT)
        if p.returncode: print(p.stdout); return p.returncode
        p=subprocess.run([str(exe)],cwd=ROOT,text=True,stdout=subprocess.PIPE,stderr=subprocess.STDOUT); print('normal:',p.stdout.strip());
        if p.returncode:return p.returncode
        san=Path(td)/'p2a-san'
        cmd[cmd.index('-O2')] = '-O1'; cmd.extend(['-fsanitize=address,undefined','-fno-sanitize-recover=all','-o',str(san)])
        cmd[cmd.index(str(exe))]=str(san) if str(exe) in cmd else cmd[-1]
        # Rebuild with sanitizer output path cleanly.
        cmd=[cc,'-std=c11','-O1','-Wall','-Wextra','-Werror','-fsanitize=address,undefined','-fno-sanitize-recover=all','-Isrc/nmplugin','tests/test_p2a_safe_buffer_store.c',*SOURCES,'-Wl,-dead_strip','-o',str(san)]
        p=subprocess.run(cmd,cwd=ROOT,text=True,stdout=subprocess.PIPE,stderr=subprocess.STDOUT)
        if p.returncode: print(p.stdout); return p.returncode
        p=subprocess.run([str(san)],cwd=ROOT,text=True,stdout=subprocess.PIPE,stderr=subprocess.STDOUT); print('sanitizer:',p.stdout.strip()); return p.returncode
if __name__=='__main__': raise SystemExit(main())
