#include "nvmtl_native_heap.h"
#include "nvmtl_native_cmdsched.h"
#include <stdio.h>
#include <string.h>
#define C(x) do { if (!(x)) { fprintf(stderr, "FAIL:%d:%s\n",__LINE__,#x); return 1; } } while(0)
#define H(op,n) ((3u<<30)|((op)<<8)|(((n)-1u)<<16))
int main(void) {
 nvmtl_heap h; nvmtl_heap_pool p; nvmtl_heap_alloc_info a,b; nvmtl_heap_pool_stats st;
 C(nvmtl_heap_init(&h,0x100000000ull,16ull*1024ull*1024ull,NVMTL_HEAP_TYPE_AUTOMATIC)==NVMTL_HEAP_OK); C(nvmtl_heap_pool_init(&p,&h)==NVMTL_HEAP_OK);
 C(nvmtl_heap_pool_acquire(&p,4096,256,1,&a)==NVMTL_HEAP_OK); nvmtl_heap_pool_get_stats(&p,&st); C(st.active_count==1&&st.cached_count==0); C(nvmtl_heap_pool_validate(&p)==NVMTL_HEAP_OK);
 C(nvmtl_heap_pool_release(&p,a.id,10)==NVMTL_HEAP_OK); C(nvmtl_heap_pool_reclaim(&p,9,0)==NVMTL_HEAP_OK); nvmtl_heap_pool_get_stats(&p,&st); C(st.pending_count==1); C(nvmtl_heap_pool_reclaim(&p,10,0)==NVMTL_HEAP_OK); C(nvmtl_heap_pool_acquire(&p,4096,256,11,&b)==NVMTL_HEAP_OK); nvmtl_heap_pool_get_stats(&p,&st); C(st.cache_hits==1&&b.offset==a.offset); C(nvmtl_heap_pool_release(&p,b.id,12)==NVMTL_HEAP_OK); C(nvmtl_heap_pool_reclaim(&p,12,0)==NVMTL_HEAP_OK); C(nvmtl_heap_pool_trim(&p,0)==NVMTL_HEAP_OK);
 nvmtl_heap_surfshare_table t; nvmtl_heap_surfshare_stats ts; C(nvmtl_heap_surfshare_init(&t,4)==NVMTL_HEAP_OK); C(nvmtl_heap_surfshare_bind(&t,1,0,1,1,3)==NVMTL_HEAP_OK); C(nvmtl_heap_surfshare_bind(&t,1,0,1,2,3)==NVMTL_HEAP_ERR_OVERLAP); C(nvmtl_heap_surfshare_retire_generation(&t,1,0,1,5)==NVMTL_HEAP_OK); C(nvmtl_heap_surfshare_reclaim(&t,4,0)==NVMTL_HEAP_OK); C(nvmtl_heap_surfshare_reclaim(&t,5,0)==NVMTL_HEAP_OK); nvmtl_heap_surfshare_get_stats(&t,&ts); C(ts.active_slots==0&&ts.pending_slots==0);
 uint32_t ib[]={H(NVMTL_NATIVE_PM4_OP_NOP,1),0}; uint64_t va=0x100000000ull; nvmtl_native_guardrail_submission sub={1,32,256,1,1,1,1,&va,1}; nvmtl_native_gfx11_guardrail_policy pol={1,1,1024,16}; C(nvmtl_native_cmdsched_validate_guardrails(&pol,&sub,ib,2)==(nvmtl_native_status)NVMTL_NATIVE_ERR_GUARDRAIL_UMA_COH); sub.has_coherency_packet=1; ib[0]=H(NVMTL_NATIVE_PM4_OP_ACQUIRE_MEM,1); C(nvmtl_native_cmdsched_validate_guardrails(&pol,&sub,ib,2)==NVMTL_NATIVE_OK); sub.wave_size=64; C(nvmtl_native_cmdsched_validate_guardrails(&pol,&sub,ib,2)==(nvmtl_native_status)NVMTL_NATIVE_ERR_GUARDRAIL_WAVE32);
 puts("test_p3b_pool_guardrails: PASS"); return 0; }
