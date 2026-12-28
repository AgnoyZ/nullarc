#include "nvmtl_native_heap.h"
#include "nvmtl_native_cmdsched.h"
#include <stdio.h>
#include <string.h>
#define C(x) do { checks++; if (!(x)) { fprintf(stderr, "FAIL:%d:%s\n",__LINE__,#x); return 1; } } while(0)
#define H(op,n) ((3u<<30)|((op)<<8)|(((n)-1u)<<16))
static int checks;

static int test_pool_stress_and_overlap(void)
{
    nvmtl_heap h; nvmtl_heap_pool p; nvmtl_heap_alloc_info a, b;
    const uint64_t sizes[] = { 256u, 4096u, 8192u, 65536u };
    const uint32_t aligns[] = { 256u, 4096u, 65536u };
    C(nvmtl_heap_init(&h, 0x200000000ull, 64ull * 1024ull * 1024ull, NVMTL_HEAP_TYPE_AUTOMATIC) == NVMTL_HEAP_OK);
    C(nvmtl_heap_pool_init(&p, &h) == NVMTL_HEAP_OK);
    C(nvmtl_heap_pool_acquire(&p, 4096u, 256u, 1u, &a) == NVMTL_HEAP_OK);
    C(nvmtl_heap_pool_release(&p, a.id, 20u) == NVMTL_HEAP_OK);
    C(nvmtl_heap_pool_reclaim(&p, 20u, NULL) == NVMTL_HEAP_OK);
    C(nvmtl_heap_pool_acquire(&p, 8192u, 256u, 21u, &b) == NVMTL_HEAP_OK);
    C(nvmtl_heap_pool_validate(&p) == NVMTL_HEAP_OK);
    C(nvmtl_heap_pool_release(&p, b.id, 22u) == NVMTL_HEAP_OK);
    C(nvmtl_heap_pool_release(&p, b.id, 22u) == NVMTL_HEAP_ERR_NOT_FOUND);
    C(nvmtl_heap_pool_reclaim(&p, 22u, NULL) == NVMTL_HEAP_OK);
    for (uint32_t i = 0; i < 500u; i++) {
        C(nvmtl_heap_pool_acquire(&p, sizes[i % 4u], aligns[i % 3u], 100u + i, &a) == NVMTL_HEAP_OK);
        C(nvmtl_heap_pool_release(&p, a.id, 100u + i) == NVMTL_HEAP_OK);
        C(nvmtl_heap_pool_reclaim(&p, 100u + i, NULL) == NVMTL_HEAP_OK);
        C(nvmtl_heap_pool_validate(&p) == NVMTL_HEAP_OK);
        C(nvmtl_heap_validate(&h) == NVMTL_HEAP_OK);
    }
    C(nvmtl_heap_pool_trim(&p, 0u) == NVMTL_HEAP_OK);
    return 0;
}

static int test_surfshare_disconnect(void)
{
    nvmtl_heap_surfshare_table table;
    nvmtl_heap_surfshare_stats stats;
    uint32_t reclaimed = 0u;
    C(nvmtl_heap_surfshare_init(&table, 4u) == NVMTL_HEAP_OK);
    C(nvmtl_heap_surfshare_bind(&table, 10u, 0u, 1u, 1u, 100u) == NVMTL_HEAP_OK);
    C(nvmtl_heap_surfshare_bind(&table, 20u, 1u, 1u, 2u, 5u) == NVMTL_HEAP_OK);
    C(nvmtl_heap_surfshare_bind(&table, 10u, 0u, 1u, 3u, 1u) == NVMTL_HEAP_ERR_OVERLAP);
    C(nvmtl_heap_surfshare_bind(&table, 10u, 0u, 0u, 3u, 1u) == NVMTL_HEAP_ERR_ARG);
    C(nvmtl_heap_surfshare_disconnect_cleanup(&table, 10u) == NVMTL_HEAP_OK);
    C(nvmtl_heap_surfshare_reclaim(&table, 10u, &reclaimed) == NVMTL_HEAP_OK);
    C(reclaimed == 1u);
    nvmtl_heap_surfshare_get_stats(&table, &stats);
    C(stats.pending_slots == 1u);
    C(nvmtl_heap_surfshare_reclaim(&table, 99u, &reclaimed) == NVMTL_HEAP_OK);
    C(reclaimed == 0u);
    C(nvmtl_heap_surfshare_reclaim(&table, 100u, &reclaimed) == NVMTL_HEAP_OK);
    C(reclaimed == 1u);
    nvmtl_heap_surfshare_get_stats(&table, &stats);
    C(stats.active_slots == 0u && stats.pending_slots == 0u);
    C(nvmtl_heap_surfshare_validate(&table) == NVMTL_HEAP_OK);
    return 0;
}

static int test_cmdsched_guardrails_submit(void)
{
    nvmtl_native_mock_transport mock;
    nvmtl_native_device *device = NULL;
    nvmtl_native_cmdsched *sched = NULL;
    nvmtl_native_device_config dcfg;
    nvmtl_native_cmdsched_config scfg;
    nvmtl_native_gfx11_guardrail_policy policy = { 1, 1, 1024u, 16u };
    nvmtl_native_guardrail_submission guard = { 1, 32u, 256u, 1u, 1u, 1u, 1u, NULL, 0u };
    uint32_t ib[] = { H(NVMTL_NATIVE_PM4_OP_ACQUIRE_MEM, 1u), 0u };
    uint64_t seq = 0u;
    C((nvmtl_native_mock_init(&mock), 1));
    nvmtl_native_device_config_init(&dcfg, nvmtl_native_mock_ops(&mock));
    C(nvmtl_native_device_create(&dcfg, &device) == NVMTL_NATIVE_OK);
    memset(&scfg, 0, sizeof(scfg)); scfg.device = device;
    C(nvmtl_native_cmdsched_create(&scfg, &sched) == NVMTL_NATIVE_OK);
    C(nvmtl_native_cmdsched_set_guardrails(sched, &policy) == NVMTL_NATIVE_OK);
    guard.has_coherency_packet = 1;
    C(nvmtl_native_cmdsched_submit(sched, &(nvmtl_native_submit_desc){ NVMTL_NATIVE_QUEUE_COMPUTE, ib, 2u, NULL, 0u, 0, 0, 0u, 0u, NULL, NULL, &guard }, &seq) == NVMTL_NATIVE_OK);
    guard.wave_size = 64u;
    C(nvmtl_native_cmdsched_submit(sched, &(nvmtl_native_submit_desc){ NVMTL_NATIVE_QUEUE_COMPUTE, ib, 2u, NULL, 0u, 0, 0, 0u, 0u, NULL, NULL, &guard }, &seq) == (nvmtl_native_status)NVMTL_NATIVE_ERR_GUARDRAIL_WAVE32);
    guard.wave_size = 32u; guard.threads_per_group = 544u;
    C(nvmtl_native_cmdsched_submit(sched, &(nvmtl_native_submit_desc){ NVMTL_NATIVE_QUEUE_COMPUTE, ib, 2u, NULL, 0u, 0, 0, 0u, 0u, NULL, NULL, &guard }, &seq) == (nvmtl_native_status)NVMTL_NATIVE_ERR_GUARDRAIL_DISPATCH);
    nvmtl_native_cmdsched_destroy(sched); nvmtl_native_device_destroy(device);
    return 0;
}
int main(void) {
 nvmtl_heap h; nvmtl_heap_pool p; nvmtl_heap_alloc_info a,b; nvmtl_heap_pool_stats st;
 C(nvmtl_heap_init(&h,0x100000000ull,16ull*1024ull*1024ull,NVMTL_HEAP_TYPE_AUTOMATIC)==NVMTL_HEAP_OK); C(nvmtl_heap_pool_init(&p,&h)==NVMTL_HEAP_OK);
 C(nvmtl_heap_pool_acquire(&p,4096,256,1,&a)==NVMTL_HEAP_OK); nvmtl_heap_pool_get_stats(&p,&st); C(st.active_count==1&&st.cached_count==0); C(nvmtl_heap_pool_validate(&p)==NVMTL_HEAP_OK);
 C(nvmtl_heap_pool_release(&p,a.id,10)==NVMTL_HEAP_OK); C(nvmtl_heap_pool_reclaim(&p,9,0)==NVMTL_HEAP_OK); nvmtl_heap_pool_get_stats(&p,&st); C(st.pending_count==1); C(nvmtl_heap_pool_reclaim(&p,10,0)==NVMTL_HEAP_OK); C(nvmtl_heap_pool_acquire(&p,4096,256,11,&b)==NVMTL_HEAP_OK); nvmtl_heap_pool_get_stats(&p,&st); C(st.cache_hits==1&&b.offset==a.offset); C(nvmtl_heap_pool_release(&p,b.id,12)==NVMTL_HEAP_OK); C(nvmtl_heap_pool_reclaim(&p,12,0)==NVMTL_HEAP_OK); C(nvmtl_heap_pool_trim(&p,0)==NVMTL_HEAP_OK);
 nvmtl_heap_surfshare_table t; nvmtl_heap_surfshare_stats ts; C(nvmtl_heap_surfshare_init(&t,4)==NVMTL_HEAP_OK); C(nvmtl_heap_surfshare_bind(&t,1,0,1,1,3)==NVMTL_HEAP_OK); C(nvmtl_heap_surfshare_bind(&t,1,0,1,2,3)==NVMTL_HEAP_ERR_OVERLAP); C(nvmtl_heap_surfshare_retire_generation(&t,1,0,1,5)==NVMTL_HEAP_OK); C(nvmtl_heap_surfshare_reclaim(&t,4,0)==NVMTL_HEAP_OK); C(nvmtl_heap_surfshare_reclaim(&t,5,0)==NVMTL_HEAP_OK); nvmtl_heap_surfshare_get_stats(&t,&ts); C(ts.active_slots==0&&ts.pending_slots==0);
 uint32_t ib[]={H(NVMTL_NATIVE_PM4_OP_NOP,1),0}; uint64_t va=0x100000000ull; nvmtl_native_guardrail_submission sub={1,32,256,1,1,1,1,&va,1}; nvmtl_native_gfx11_guardrail_policy pol={1,1,1024,16}; C(nvmtl_native_cmdsched_validate_guardrails(&pol,&sub,ib,2)==(nvmtl_native_status)NVMTL_NATIVE_ERR_GUARDRAIL_UMA_COH); sub.has_coherency_packet=1; ib[0]=H(NVMTL_NATIVE_PM4_OP_ACQUIRE_MEM,1); C(nvmtl_native_cmdsched_validate_guardrails(&pol,&sub,ib,2)==NVMTL_NATIVE_OK); sub.wave_size=64; C(nvmtl_native_cmdsched_validate_guardrails(&pol,&sub,ib,2)==(nvmtl_native_status)NVMTL_NATIVE_ERR_GUARDRAIL_WAVE32);
 C(test_pool_stress_and_overlap() == 0);
 C(test_surfshare_disconnect() == 0);
 C(test_cmdsched_guardrails_submit() == 0);
 printf("test_p3b_pool_guardrails: PASS (%d checks)\n", checks);
 return 0; }
