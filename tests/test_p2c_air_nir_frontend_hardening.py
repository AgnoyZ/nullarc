#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Offline P2-C AIR frontend hardening checks against release/debug Mesa + ACO."""
from __future__ import annotations
import os, pathlib, re, subprocess, sys
ROOT=pathlib.Path(__file__).resolve().parent.parent
WORK=ROOT/'build'/'p2c-air-nir-frontend'; BIN=WORK/'bin'; LOG=WORK/'logs'
FRONT=ROOT/'tools'/'stage3_air_nir_poc'; FIX=ROOT/'tests'/'fixtures'/'stage3_air'
sys.path.insert(0,str(ROOT/'tests'))
import test_item405_nir_probe as common
SRC=r'''#include <stdio.h>
#include <stdlib.h>
#include "air_nir_abi.h"
#include "air_nir_internal.h"
static char *readf(const char*p){FILE*f=fopen(p,"rb");if(!f)return NULL;fseek(f,0,SEEK_END);long n=ftell(f);fseek(f,0,SEEK_SET);char*s=malloc((size_t)n+1);if(!s){fclose(f);return NULL;}size_t z=fread(s,1,(size_t)n,f);fclose(f);if(z!=(size_t)n){free(s);return NULL;}s[n]=0;return s;}
int main(int c,char**v){if(c!=5)return 2;unsigned st=strtoul(v[2],0,10),fl=strtoul(v[3],0,10),w=strtoul(v[4],0,10);char*ll=readf(v[1]);if(!ll)return 2;air_nir_opts o={.stage=st,.flags=fl,.wave_size=w,.tg={1,1,1}};char e[1024]={0};air_nir_shader*s=NULL;int r=air_nir_compile_text(ll,&o,&s,e,sizeof e);free(ll);if(r){printf("COMPILE rc=%d err=%s\n",r,e);return 0;}r=air_nir_validate(s,e,sizeof e);if(r){printf("VALIDATE rc=%d err=%s\n",r,e);air_nir_free(s);return 1;}void*isa=NULL;size_t n=0;air_nir_stats q={0};r=air_nir_to_isa(s,&isa,&n,&q,e,sizeof e);unsigned last=n>=4?((unsigned*)isa)[n/4-1]:0;printf("RESULT rc=%d bytes=%zu last=%08x user_sgpr=%u vs_params=%u ps_inputs=%u col_fmt=%08x\n",r,n,last,q.user_sgpr,q.vs_param_exports,q.n_ps_input_cntl,q.spi_shader_col_format);printf("ABI buffers=%u scalars=%u\n",s->num_buffers,s->num_scalars);if(r)printf("ACO err=%s\n",e);free(isa);air_nir_free(s);return r||n<4||last!=0xBFB00000?1:0;}
'''
def run(cmd,env=None):return subprocess.run([str(x) for x in cmd],cwd=ROOT,env=env,text=True,stdout=subprocess.PIPE,stderr=subprocess.STDOUT,timeout=1800)
def main():
 WORK.mkdir(parents=True,exist_ok=True); BIN.mkdir(exist_ok=True); LOG.mkdir(exist_ok=True)
 mesa=pathlib.Path(os.environ.get('MESA_DIR',pathlib.Path.home()/'gpu/stage3-phase0/mesa-min')); variants={'release':mesa/'build','debug':mesa/'build-dbg'}
 src=WORK/'probe.c';src.write_text(SRC); bins={}; checks=0; failures=[]
 def check(ok,msg):
  nonlocal checks;checks+=1
  if not ok:failures.append(msg)
 for name,b in variants.items():
  for suffix,extra in [('plain',()),('asan',('-fsanitize=address,undefined','-fno-sanitize-recover=all'))]:
   out=BIN/f'p2c_{name}_{suffix}'; args=common.mesa_build_args(mesa,b,name);args[args.index(str(common.PROBE_SRC))]=str(src);args[args.index('-o')+1:args.index('-o')+1]=[str(out)];args[1:1]=list(extra)
   p=run(args);(LOG/f'build_{name}_{suffix}.log').write_text(p.stdout);check(p.returncode==0 and out.exists(),f'build {name}/{suffix}: {p.stdout[-500:]}');bins[name,suffix]=out
 if failures: print('FAIL build',*failures,sep='\n');return 1
 positives=[('p2c_empty_kernel_valid.ll',1,0),('p2c_interp_vs.ll',2,2),('p2c_interp_fs.ll',3,2),('p2c_vec_cmp_gep_phi.ll',1,0),('p2c_tex2d_sample_write.ll',1,1)]
 for variant in ('release','debug'):
  for suffix in ('plain','asan'):
   env=dict(os.environ);env['ASAN_OPTIONS']='detect_leaks=0';env['UBSAN_OPTIONS']='halt_on_error=1'
   for file,stage,flags in positives:
    p=run([bins[variant,suffix],FIX/file,str(stage),str(flags),32],env);name=f'{variant}/{suffix}/{file}';(LOG/(name.replace('/','_')+'.log')).write_text(p.stdout)
    check(p.returncode==0 and 'RESULT rc=0' in p.stdout and 'last=bfb00000' in p.stdout,f'{name} positive failed: {p.stdout[-500:]}')
    if file=='p2c_empty_kernel_valid.ll':check('user_sgpr=0' in p.stdout and 'ABI buffers=0 scalars=0' in p.stdout,f'{name} empty ABI: {p.stdout}')
    if file=='p2c_interp_vs.ll':check('vs_params=2' in p.stdout,f'{name} VS params: {p.stdout}')
    if file=='p2c_interp_fs.ll':check('ps_inputs=2' in p.stdout and re.search(r'col_fmt=0*[1-9a-f]',p.stdout),f'{name} FS inputs/format: {p.stdout}')
   negatives=[('p2c_empty_kernel_missing_md.ll',1,0,-4),('p2c_empty_kernel_nonempty_md.ll',1,0,-2),('p2c_empty_kernel_bad_store.ll',1,0,-2),('p2c_tex2d_sample_write.ll',1,0,-3)]
   for file,stage,flags,want in negatives:
    p=run([bins[variant,suffix],FIX/file,str(stage),str(flags),32],env);check(p.returncode==0 and f'COMPILE rc={want}' in p.stdout,f'{variant}/{suffix}/{file}: {p.stdout[-400:]}')
   p=run([bins[variant,suffix],FIX/'p2c_empty_kernel_valid.ll','1','0','64'],env);check(p.returncode==0 and 'COMPILE rc=-1' in p.stdout,f'{variant}/{suffix} wave gate {p.stdout}')
 # Build and audit the dylib in ignored build output.
 dylib=WORK/'libnullarc_air_nir.dylib'; env=dict(os.environ,MESA_DIR=str(mesa),MESA_BUILD=str(variants['release']))
 p=run(['sh',FRONT/'build_dylib.sh',dylib],env);check(p.returncode==0 and dylib.exists(),f'dylib build: {p.stdout[-500:]}')
 for path in [*bins.values(),dylib]:
  p=run(['otool','-L',path]); bad=re.findall(r'(?i)(libllvm|vulkan|radv|turnip|metal2vulkan)',p.stdout);check(p.returncode==0 and not bad,f'dependency audit {path.name}: {bad} {p.stdout}')
 if failures:print('FAIL',*failures,sep='\n');return 1
 print(f'test_p2c_air_nir_frontend_hardening.py: OK ({checks} checks; release+debug+ASAN/UBSan; NIR validation + ACO)');return 0
if __name__=='__main__':raise SystemExit(main())
