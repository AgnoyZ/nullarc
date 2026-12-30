#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <IOKit/IOReturn.h>
#include "../src/nmplugin/nvmtl_native_objc_bridge.h"
#include "../src/nmplugin/nvmtl_native_phx_transport.h"

typedef struct { int proxy_rc, direct_rc, proxy_calls, direct_calls, closes; uint32_t build, minor, flags, vmid, max_ibs, wave32; } fixture;
typedef struct { uint32_t wave32, interlock; unsigned creates, queries, destroys; } caps_fixture;
static int open_proxy(void *p, uint64_t port, uint32_t type, uint64_t *out) { fixture *f=p; assert(port==77 && type==PHXN_UC_TYPE); f->proxy_calls++; if(f->proxy_rc)return f->proxy_rc; *out=1; return 0; }
static int open_direct(void *p,uint32_t type,uint64_t *out) { fixture*f=p; assert(type==PHXN_UC_TYPE); f->direct_calls++; if(f->direct_rc)return f->direct_rc; *out=2; return 0; }
static void close_conn(void*p,uint64_t c){(void)c;((fixture*)p)->closes++;}
static int call(void*p,uint64_t c,uint32_t s,nvmtl_phx_call*a){ fixture*f=p;(void)c;
 if(s==PHXN_SEL_HELLO){if(a->scalar_out_capacity<4)return -1;a->scalar_out[0]=PHXN_ABI_VERSION|((uint64_t)f->minor<<16)|PHXN_HELLO_F_SURFSHARE;a->scalar_out[1]=f->build;a->scalar_out[2]=f->max_ibs;a->scalar_out[3]=f->vmid;*a->scalar_out_count=4;return 0;}
 if(s==PHXN_SEL_QUERYINFO){struct phxn_info i;memset(&i,0,sizeof i);i.abi_version=PHXN_ABI_VERSION;i.kext_build=f->build;i.flags=f->flags;i.vmid=f->vmid;i.ring_size_dw=4096;i.max_ibs=f->max_ibs;i.vram_vis_total=1ull<<30;i.vram_vis_free=1ull<<29;i.gtt_cap=1ull<<30;i.va_low_first=0x10000;i.va_low_last=0x7fffffffffff;i.va_high_first=0xffff800000000000ull;i.va_high_last=UINT64_MAX;i.max_bos=PHXN_MAX_BOS;i.fence_slots=PHXN_FENCE_SLOTS;i.reserved[2]=f->minor;memcpy(a->struct_out,&i,sizeof i);*a->struct_out_size=sizeof i;return 0;}
 if(s==PHXN_SEL_CTX){struct phxn_ctx x;memcpy(&x,a->struct_in,sizeof x);if(x.op==PHX_AMDGPU_CTX_OP_ALLOC_CTX)x.op=1;else x.op=0;memcpy(a->struct_out,&x,sizeof x);*a->struct_out_size=sizeof x;return 0;} return NVMTL_PHX_IO_UNSUPPORTED; }
static int map(void*p,uint64_t c,uint32_t t,void**o,uint64_t*z){(void)p;(void)c;(void)t;(void)o;(void)z;return NVMTL_PHX_IO_UNSUPPORTED;}
static void unmap(void*p,uint64_t c,uint32_t t,void*q){(void)p;(void)c;(void)t;(void)q;}
static uint64_t time_ns(void*p){(void)p;return 1;}
static fixture fresh(void){fixture f={0};f.build=36;f.minor=12;f.flags=0x706u;f.vmid=8;f.max_ibs=64;f.wave32=1;return f;}
static nvmtl_phx_iokit_ops ops(fixture*f){nvmtl_phx_iokit_ops o={0};o.open_service_port=open_proxy;o.open_service=open_direct;o.close_service=close_conn;o.call_method=call;o.map_memory=map;o.unmap_memory=unmap;o.monotonic_time_ns=time_ns;o.ctx=f;return o;}
static int ctx_create(void *p,uint32_t port,void **out){caps_fixture*f=p;assert(port==77);f->creates++;*out=f;return 0;}
static int ctx_caps(void *p,void *b,nvmtl_strict_device_caps_t *caps){caps_fixture*f=p;assert(b==f);f->queries++;memset(caps,0,sizeof(*caps));caps->supports_wave32=f->wave32;caps->wave32_interlock_active=f->interlock;return 0;}
static void ctx_destroy(void *p,void *b){caps_fixture*f=p;assert(b==f);f->destroys++;}
int main(void){
 fixture f=fresh(); nvmtl_phx_iokit_ops io=ops(&f); void*b=NULL;
 assert(nvmtl_strict_production_create_with_iokit_ops(&io,77,&b)==0&&b); assert(f.proxy_calls==1&&f.direct_calls==0);
 const nvmtl_strict_bootstrap_diag_t *d=nvmtl_strict_device_last_bootstrap_diag(); assert(d->open_path==1&&d->stage==9&&d->status==0&&d->kern_return==0&&d->observed_abi_version==1&&d->observed_abi_minor==12&&d->observed_kext_build==36&&d->observed_flags==0x706&&d->observed_vmid==8&&d->observed_max_ibs==64);
 FILE *src=fopen("src/nmplugin/nvmtl_native_objc_bridge.c","rb"); assert(src); char text[8192];size_t n=fread(text,1,sizeof(text)-1,src);fclose(src);text[n]=0;assert(strstr(text,"preferred_service_port = (uint64_t)accelerator_port"));assert(!strstr(text,"(void)accelerator_port"));
 f=fresh(); f.proxy_rc=kIOReturnUnsupported; io=ops(&f); assert(nvmtl_strict_production_create_with_iokit_ops(&io,77,&b)==0); d=nvmtl_strict_device_last_bootstrap_diag();assert(f.proxy_calls==1&&f.direct_calls==1&&d->open_path==2&&d->status==0&&d->kern_return==0);
 f=fresh(); f.proxy_rc=kIOReturnNotPrivileged; io=ops(&f); assert(nvmtl_strict_production_create_with_iokit_ops(&io,77,&b)!=0); d=nvmtl_strict_device_last_bootstrap_diag();assert(f.direct_calls==0&&d->open_path==1&&d->stage==1&&d->status==kIOReturnNotPrivileged&&d->kern_return==kIOReturnNotPrivileged);
 f=fresh(); f.build=35; io=ops(&f); assert(nvmtl_strict_production_create_with_iokit_ops(&io,77,&b)!=0); d=nvmtl_strict_device_last_bootstrap_diag();assert(d->stage==4&&d->observed_kext_build==35&&d->mismatch_mask==2u);
 f=fresh(); f.minor=11; io=ops(&f); assert(nvmtl_strict_production_create_with_iokit_ops(&io,77,&b)!=0); d=nvmtl_strict_device_last_bootstrap_diag();assert(d->stage==4&&d->observed_abi_minor==11&&d->mismatch_mask==2u);
 f=fresh(); f.flags=0x80000000u; io=ops(&f); assert(nvmtl_strict_production_create_with_iokit_ops(&io,77,&b)!=0); d=nvmtl_strict_device_last_bootstrap_diag();assert(d->stage==7&&d->observed_flags==0x80000000u&&d->mismatch_mask==0x200u);
 f=fresh(); f.vmid=7; io=ops(&f); assert(nvmtl_strict_production_create_with_iokit_ops(&io,77,&b)!=0); d=nvmtl_strict_device_last_bootstrap_diag();assert(d->stage==4&&d->observed_vmid==7&&d->mismatch_mask==2u);
 f=fresh(); f.max_ibs=63; io=ops(&f); assert(nvmtl_strict_production_create_with_iokit_ops(&io,77,&b)!=0); d=nvmtl_strict_device_last_bootstrap_diag();assert(d->stage==4&&d->observed_max_ibs==63&&d->mismatch_mask==2u);
 caps_fixture cf={1,1,0,0,0}; nvmtl_strict_device_factory_t factory={ctx_create,ctx_caps,ctx_destroy,&cf}; nvmtl_strict_device_ctx_t *ctx=NULL;
 assert(nvmtl_strict_device_ctx_create(77,&factory,&ctx)==0&&ctx);d=nvmtl_strict_device_last_bootstrap_diag();assert(d->stage==10&&d->status==0&&d->kern_return==0&&d->observed_wave32==1&&d->wave32_interlock==1);nvmtl_strict_device_ctx_destroy(ctx);assert(cf.destroys==1);
 cf.wave32=0;assert(nvmtl_strict_device_ctx_create(77,&factory,&ctx)!=0&&ctx==NULL);d=nvmtl_strict_device_last_bootstrap_diag();assert(d->stage==16&&d->status==-1&&d->mismatch_mask==0x8000u&&d->observed_wave32==0&&d->wave32_interlock==1&&cf.destroys==2);
 assert(nvmtl_strict_device_ctx_create(0,&factory,&ctx)!=0&&ctx==NULL);d=nvmtl_strict_device_last_bootstrap_diag();assert(d->stage==10&&d->status==-1&&d->mismatch_mask==0x2000u&&cf.creates==2);
 puts("test_strict_bootstrap_proxy: PASS proxy, fallback, ABI rejection matrix and source guard"); return 0;
}
