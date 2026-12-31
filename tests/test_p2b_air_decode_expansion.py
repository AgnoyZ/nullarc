#!/usr/bin/env python3
from pathlib import Path
import hashlib, os, subprocess, tempfile
ROOT=Path(__file__).resolve().parent.parent
def run(cmd, env=None): return subprocess.run(cmd,cwd=ROOT,text=True,stdout=subprocess.PIPE,stderr=subprocess.PIPE,env=env or os.environ.copy())
def main():
    c=(ROOT/"src/nmplugin/nvmtl_air_decode.c").read_text(); h=(ROOT/"src/nmplugin/nvmtl_air_decode.h").read_text(); g=(ROOT/"src/nmplugin/nvmtl_air_gateway.c").read_text()
    required=["NVMTL_AIR_SEM_INST_CALL_ARG_EXT","NVMTL_AIR_SEMANTIC_FLAG_CMP_SELECT_GEP_PHI","NVMTL_AIR_SEMANTIC_FLAG_TEX_CALL","air.sample_texture_2d.","air.write_texture_2d.","nv_tb_texture_call","NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT"]
    assert all(x in c+h+g for x in required)
    with tempfile.TemporaryDirectory() as td:
        out=Path(td)/"p2b"
        dylib = os.environ.get("ITEM327_NIR_DYLIB")
        frontend_args = [str(Path(dylib).resolve(strict=True))] if dylib else []
        base=[os.environ.get("CC","cc"),"-std=c11","-O2","-Wall","-Wextra","-Werror","-ffunction-sections","-fdata-sections","-Isrc/nmplugin","tests/test_p2b_air_decode_expansion.c","src/nmplugin/nvmtl_air_decode.c","src/nmplugin/nvmtl_air_constants.c","src/nmplugin/nvmtl_air_gateway.c","-Wl,-dead_strip","-lpthread","-o",str(out)]
        p=run(base); assert p.returncode==0,p.stderr
        p=run([str(out), *frontend_args]); assert p.returncode==0,p.stdout+p.stderr
        print("Normal", p.stdout.strip())
        san=Path(td)/"p2b-asan"; p=run(base[:-2]+["-fsanitize=address,undefined","-fno-sanitize-recover=all","-o",str(san)]); assert p.returncode==0,p.stderr
        p=run([str(san), *frontend_args],dict(os.environ,ASAN_OPTIONS="detect_leaks=0",UBSAN_OPTIONS="halt_on_error=1")); assert p.returncode==0,p.stdout+p.stderr
        print("ASan/UBSan", p.stdout.strip())
    print("test_p2b_air_decode_expansion: OK")
if __name__=="__main__": main()
