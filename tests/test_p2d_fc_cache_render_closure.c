/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
#include "nvmtl_air_nir_isa_cache.h"
#include "nvmtl_air_nir_fc_encode.h"
#include "nvmtl_air_strict_compile.h"
#include "nvmtl_air_render_capture.h"
#include "nvmtl_air_nvsc.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <dirent.h>
#include <sys/stat.h>

static int failures;
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); failures++; } } while (0)
static unsigned checks;
#undef CHECK
#define CHECK(x) do { checks++; if (!(x)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); failures++; } } while (0)
typedef struct { uint8_t data[4096]; size_t len; } nvsc_fixture_t;
static void put32(uint8_t *p, uint32_t v) { p[0]=(uint8_t)v; p[1]=(uint8_t)(v>>8); p[2]=(uint8_t)(v>>16); p[3]=(uint8_t)(v>>24); }
static void put64(uint8_t *p, uint64_t v) { for (unsigned i=0;i<8;i++) p[i]=(uint8_t)(v>>(8u*i)); }
static void remove_dir(const char *path) { DIR *d=opendir(path); if(!d)return; struct dirent *e; char child[1024]; while((e=readdir(d))) if(strcmp(e->d_name,".")&&strcmp(e->d_name,"..")){snprintf(child,sizeof child,"%s/%s",path,e->d_name); unlink(child);} closedir(d); rmdir(path); }
static void make_nvsc(nvsc_fixture_t *fx, uint32_t stage, int interp, const char *entry)
{
    memset(fx, 0, sizeof *fx); uint8_t *b=fx->data; const size_t en=strlen(entry);
    const uint32_t plain[2]={0xBF800000u,0xBFB00000u}, ngg[3]={0xBE8E010Cu,0xBF800000u,0xBFB00000u};
    const int isngg=(stage==NVMTL_AIR_NVSC_STAGE_VERTEX && interp);
    const uint32_t *isa=isngg?ngg:plain; const size_t il=isngg?sizeof ngg:sizeof plain;
    const size_t total=NVMTL_AIR_NVSC_HEADER_BYTES+en+1u+il;
    memcpy(b+NVMTL_AIR_NVSC_OFF_MAGIC,NVMTL_AIR_NVSC_MAGIC,4);
    put32(b+NVMTL_AIR_NVSC_OFF_VERSION,NVMTL_AIR_NVSC_VERSION); put32(b+NVMTL_AIR_NVSC_OFF_STAGE,stage);
    put32(b+NVMTL_AIR_NVSC_OFF_NATIVE_KIND,NVMTL_AIR_NVSC_NATIVE_GRAPHICS); put32(b+NVMTL_AIR_NVSC_OFF_NATIVE_STATUS,0);
    put32(b+NVMTL_AIR_NVSC_OFF_ENTRY_LEN,(uint32_t)en); put64(b+NVMTL_AIR_NVSC_OFF_ISA_LEN,il); put64(b+NVMTL_AIR_NVSC_OFF_TEXT_LEN,1);
    put32(b+NVMTL_AIR_NVSC_OFF_INSTRUCTIONS,isngg?3:2); put32(b+NVMTL_AIR_NVSC_OFF_ARG_ABI,NULLARC_AIR_NIR_LAYOUT_DIRECT);
    put32(b+NVMTL_AIR_NVSC_OFF_WAVE_SIZE,32); put32(b+NVMTL_AIR_NVSC_OFF_EXEC_SIZE,32);
    put32(b+NVMTL_AIR_NVSC_OFF_LAYOUT_VALID,1); put32(b+NVMTL_AIR_NVSC_OFF_SUMMARY_PRESENT,1);
    put32(b+NVMTL_AIR_NVSC_OFF_GFX_DESC_TABLE_SGPR,NULLARC_AIR_NIR_GFX_SGPR_NONE);
    put32(b+NVMTL_AIR_NVSC_OFF_GFX_ATTR_RING_SGPR,NULLARC_AIR_NIR_GFX_SGPR_NONE);
    if(stage==NVMTL_AIR_NVSC_STAGE_VERTEX) {
        put32(b+NVMTL_AIR_NVSC_OFF_VGPRS,interp?32:16); put32(b+NVMTL_AIR_NVSC_OFF_SGPRS,108);
        put32(b+NVMTL_AIR_NVSC_OFF_RSRC1,interp?0x082C0003u:0x082C0001u); put32(b+NVMTL_AIR_NVSC_OFF_RSRC2,interp?0xDu:4u);
        put32(b+NVMTL_AIR_NVSC_OFF_RSRC3,0x003FFFFFu); put32(b+NVMTL_AIR_NVSC_OFF_RSRC4,interp?0x03800001u:0x01800001u);
        put32(b+NVMTL_AIR_NVSC_OFF_SCRATCH_PER_WAVE,interp?3072:0); put32(b+NVMTL_AIR_NVSC_OFF_USER_SGPR_COUNT,interp?6:2);
        put32(b+NVMTL_AIR_NVSC_OFF_N_BUFFERS,1); put32(b+NVMTL_AIR_NVSC_OFF_N_ARG_SLOTS,1);
        put32(b+NVMTL_AIR_NVSC_OFF_FEATURE_FLAGS,interp?NVMTL_AIR_NVSC_GFX_FEATURE_VS_HAS_ATTR_RING:0);
        put32(b+NVMTL_AIR_NVSC_OFF_GFX_SPI_SHADER_POS_FORMAT,4); put32(b+NVMTL_AIR_NVSC_OFF_GFX_VS_PARAM_EXPORTS,interp?1:0);
        put32(b+NVMTL_AIR_NVSC_OFF_GFX_ATTR_RING_SGPR,interp?2:NULLARC_AIR_NIR_GFX_SGPR_NONE);
        put32(b+NVMTL_AIR_NVSC_OFF_GFX_NUM_OUTPUTS,interp?2:1); put32(b+NVMTL_AIR_NVSC_OFF_BUFFER_BINDING,1);
        put32(b+NVMTL_AIR_NVSC_OFF_BUFFER_ACCESS,NVMTL_AIR_NVSC_ACCESS_READ); put32(b+NVMTL_AIR_NVSC_OFF_BUFFER_TYPE_SIZE,interp?32:16);
        put32(b+NVMTL_AIR_NVSC_OFF_BUFFER_TYPE_ALIGN,16); put32(b+NVMTL_AIR_NVSC_OFF_BUFFER_FLAGS,NVMTL_AIR_NVSC_BUFFER_FLAG_ACCESSED);
        put32(b+NVMTL_AIR_NVSC_OFF_ARG_SLOTS,NULLARC_AIR_NIR_SLOT_BUFFER); put32(b+NVMTL_AIR_NVSC_OFF_ARG_SLOTS+4,0); put32(b+NVMTL_AIR_NVSC_OFF_ARG_SLOTS+12,2);
    } else {
        put32(b+NVMTL_AIR_NVSC_OFF_VGPRS,16); put32(b+NVMTL_AIR_NVSC_OFF_SGPRS,108); put32(b+NVMTL_AIR_NVSC_OFF_RSRC1,interp?0x002CC001u:0x002C0001u);
        put32(b+NVMTL_AIR_NVSC_OFF_RSRC3,0x007F003Fu); put32(b+NVMTL_AIR_NVSC_OFF_RSRC4,interp?0x00030000u:0x00020000u);
        put32(b+NVMTL_AIR_NVSC_OFF_FEATURE_FLAGS,interp?(1u<<8):0); put32(b+NVMTL_AIR_NVSC_OFF_GFX_SPI_PS_INPUT_ENA,2);
        put32(b+NVMTL_AIR_NVSC_OFF_GFX_SPI_PS_INPUT_ADDR,2); put32(b+NVMTL_AIR_NVSC_OFF_GFX_SPI_PS_IN_CONTROL,interp?0x8001:0x8000);
        put32(b+NVMTL_AIR_NVSC_OFF_GFX_SPI_SHADER_COL_FORMAT,4); put32(b+NVMTL_AIR_NVSC_OFF_GFX_CB_SHADER_MASK,15);
        put32(b+NVMTL_AIR_NVSC_OFF_GFX_SPI_BARYC_CNTL,0x20000); put32(b+NVMTL_AIR_NVSC_OFF_GFX_DB_SHADER_CONTROL,0x10);
        put32(b+NVMTL_AIR_NVSC_OFF_GFX_PS_INPUT_CNTL_COUNT,interp?1:0); put32(b+NVMTL_AIR_NVSC_OFF_GFX_NUM_OUTPUTS,1);
    }
    size_t off=NVMTL_AIR_NVSC_HEADER_BYTES; memcpy(b+off,entry,en); off+=en; b[off++]='x'; memcpy(b+off,isa,il); fx->len=total;
}

int main(void)
{
    uint8_t fp[32] = {1};
    const char *ir = "!air.kernel = !{!0}\n!0 = !{ptr @main}\n";
    nullarc_air_nir_fc_spec_t specs[2];
    memset(specs, 0xa5, sizeof specs);
    specs[0].index = 2; specs[0].data_type = NULLARC_AIR_NIR_FC_TYPE_FLOAT; specs[0].byte_size = 4;
    specs[1].index = 0; specs[1].data_type = NULLARC_AIR_NIR_FC_TYPE_BOOL; specs[1].byte_size = 1;
    specs[0].value[0] = 0; specs[0].value[1] = 0; specs[0].value[2] = 192; specs[0].value[3] = 63;
    specs[1].value[0] = 1;
    nvmtl_air_nir_cache_id_t id;
    memset(&id, 0, sizeof id);
    id.ll = ir; id.ll_len = strlen(ir); id.abi_version = NVMTL_ISA_ABI_COMPUTE_V1;
    id.stage = NVMTL_ISA_STAGE_CS; id.wave_size = 32; id.fc_specs = specs;
    id.fc_spec_count = 2; id.dylib_fingerprint = fp;
    nvmtl_isa_cache_key_t key_a, key_b;
    CHECK(nvmtl_air_nir_cache_compute_key(&id, &key_a) == NVMTL_ISA_OK);
    nullarc_air_nir_fc_spec_t swap = specs[0]; specs[0] = specs[1]; specs[1] = swap;
    CHECK(nvmtl_air_nir_cache_compute_key(&id, &key_b) == NVMTL_ISA_OK);
    CHECK(memcmp(key_a.bytes, key_b.bytes, sizeof key_a.bytes) == 0);
    specs[1].value[31] ^= 0x5a;
    CHECK(nvmtl_air_nir_cache_compute_key(&id, &key_b) == NVMTL_ISA_OK);
    CHECK(memcmp(key_a.bytes, key_b.bytes, sizeof key_a.bytes) == 0);
    specs[1].value[31] ^= 0x5a;
    for (unsigned i = 0; i < 64u; i++) {
        CHECK(nvmtl_air_nir_cache_compute_key(&id, &key_b) == NVMTL_ISA_OK);
        CHECK(memcmp(key_a.bytes, key_b.bytes, sizeof key_a.bytes) == 0);
    }
    id.entry_name = "other_entry";
    CHECK(nvmtl_air_nir_cache_compute_key(&id, &key_b) == NVMTL_ISA_OK);
    CHECK(memcmp(key_a.bytes, key_b.bytes, sizeof key_a.bytes) != 0);
    id.entry_name = "bad/name";
    CHECK(nvmtl_air_nir_cache_compute_key(&id, &key_b) != NVMTL_ISA_OK);
    char cache_dir[1024]; snprintf(cache_dir,sizeof cache_dir,"build/p2d-fc-cache-render-closure/cache-%ld",(long)getpid());
    mkdir("build/p2d-fc-cache-render-closure",0700); mkdir(cache_dir,0700);
    nvmtl_air_nir_isa_cache_config_t cfg; nvmtl_air_nir_isa_cache_config_init(&cfg);
    snprintf(cfg.dir,sizeof cfg.dir,"%s",cache_dir);
    nvmtl_air_nir_isa_cache_t *cache=NULL; CHECK(nvmtl_air_nir_isa_cache_open(&cfg,&cache)==NVMTL_ISA_OK);
    nvmtl_isa_entry_meta_t meta; id.fc_specs=NULL; id.fc_spec_count=0; id.entry_name=NULL;
    specs[0].index=2; specs[1].index=0;
    CHECK(nvmtl_air_nir_cache_build_meta(&id,&meta)==NVMTL_ISA_OK);
    uint8_t isa[8]={0}; ((uint32_t *)(void *)isa)[1]=0xBFB00000u;
    nvmtl_air_nir_compiled compiled; memset(&compiled,0,sizeof compiled); compiled.isa=isa; compiled.isa_bytes=sizeof isa;
    compiled.instructions=2; compiled.wave_size=32; compiled.exec_size=32; compiled.layout_valid=1;
    nvmtl_air_nir_compiled got;
    CHECK(nvmtl_air_nir_isa_cache_get_compute(cache,&meta,&got)==NVMTL_ISA_ERR_MISS);
    CHECK(nvmtl_air_nir_isa_cache_put_compute(cache,&meta,&compiled)==NVMTL_ISA_OK);
    for(unsigned i=0;i<64;i++) {
        CHECK(nvmtl_air_nir_isa_cache_get_compute(cache,&meta,&got)==NVMTL_ISA_OK);
        CHECK(got.isa_bytes==sizeof isa); nvmtl_air_nir_compiled_free(&got);
    }
    nvmtl_air_nir_isa_cache_stats_t stats; nvmtl_air_nir_isa_cache_stats(cache,&stats); CHECK(stats.hits>=64);
    CHECK(nvmtl_air_nir_isa_cache_put_compute(cache,&meta,&compiled)==NVMTL_ISA_OK);
    nvmtl_air_nir_isa_cache_close(cache); cache=NULL;
    DIR *entries=opendir(cache_dir); struct dirent *entry=NULL; char cache_file[1200]={0};
    if(entries){while((entry=readdir(entries))) {size_t n=strlen(entry->d_name); if(n>6 && strcmp(entry->d_name+n-6,".nmisa")==0){snprintf(cache_file,sizeof cache_file,"%s/%s",cache_dir,entry->d_name);break;}} closedir(entries);}
    FILE *corrupt=fopen(cache_file,"r+b"); CHECK(corrupt!=NULL); if(corrupt){fseek(corrupt,0,SEEK_END);long n=ftell(corrupt);CHECK(n>10);fseek(corrupt,n/2,SEEK_SET);int byte=fgetc(corrupt);fseek(corrupt,n/2,SEEK_SET);fputc(byte^0x40,corrupt);fclose(corrupt);}
    CHECK(nvmtl_air_nir_isa_cache_open(&cfg,&cache)==NVMTL_ISA_OK);
    nvmtl_isa_status_t corrupt_status=nvmtl_air_nir_isa_cache_get_compute(cache,&meta,&got); fprintf(stderr,"corrupt-status=%d file=%s\n",corrupt_status,cache_file); CHECK(corrupt_status!=NVMTL_ISA_OK);
    CHECK(nvmtl_air_nir_isa_cache_put_compute(cache,&meta,&compiled)==NVMTL_ISA_OK);
    CHECK(nvmtl_air_nir_isa_cache_get_compute(cache,&meta,&got)==NVMTL_ISA_OK); nvmtl_air_nir_compiled_free(&got);
    for(unsigned i=0;i<63;i++) {
        nvmtl_air_nir_isa_cache_close(cache); cache=NULL;
        entries=opendir(cache_dir); cache_file[0]=0;
        if(entries){while((entry=readdir(entries))) {size_t n=strlen(entry->d_name); if(n>6 && strcmp(entry->d_name+n-6,".nmisa")==0){snprintf(cache_file,sizeof cache_file,"%s/%s",cache_dir,entry->d_name);break;}} closedir(entries);}
        corrupt=fopen(cache_file, i&1u ? "wb" : "r+b"); CHECK(corrupt!=NULL);
        if(corrupt){if(i&1u){fwrite("bad",1,3,corrupt);}else{fseek(corrupt,24,SEEK_SET);int byte=fgetc(corrupt);fseek(corrupt,24,SEEK_SET);fputc(byte^1,corrupt);}fclose(corrupt);}
        CHECK(nvmtl_air_nir_isa_cache_open(&cfg,&cache)==NVMTL_ISA_OK);
        CHECK(nvmtl_air_nir_isa_cache_get_compute(cache,&meta,&got)!=NVMTL_ISA_OK);
        CHECK(nvmtl_air_nir_isa_cache_put_compute(cache,&meta,&compiled)==NVMTL_ISA_OK);
        CHECK(nvmtl_air_nir_isa_cache_get_compute(cache,&meta,&got)==NVMTL_ISA_OK);
        nvmtl_air_nir_compiled_free(&got);
    }
    nvmtl_air_nir_isa_cache_close(cache); cache=NULL;
    entries=opendir(cache_dir); cache_file[0]=0;
    if(entries){while((entry=readdir(entries))) {size_t n=strlen(entry->d_name); if(n>6 && strcmp(entry->d_name+n-6,".nmisa")==0){snprintf(cache_file,sizeof cache_file,"%s/%s",cache_dir,entry->d_name);break;}} closedir(entries);}
    corrupt=fopen(cache_file,"wb"); CHECK(corrupt!=NULL); if(corrupt){fwrite("bad",1,3,corrupt);fclose(corrupt);}
    CHECK(nvmtl_air_nir_isa_cache_open(&cfg,&cache)==NVMTL_ISA_OK);
    CHECK(nvmtl_air_nir_isa_cache_get_compute(cache,&meta,&got)!=NVMTL_ISA_OK);
    CHECK(nvmtl_air_nir_isa_cache_put_compute(cache,&meta,&compiled)==NVMTL_ISA_OK);
    nvmtl_air_nir_isa_cache_close(cache); cache=NULL; remove_dir(cache_dir);
    id.entry_name = NULL;
    specs[1].data_type = NULLARC_AIR_NIR_FC_TYPE_UINT32;
    specs[1].byte_size = 8u;
    CHECK(nvmtl_air_nir_cache_compute_key(&id, &key_b) == NVMTL_ISA_OK);
    CHECK(memcmp(key_a.bytes, key_b.bytes, sizeof key_a.bytes) != 0);
    specs[1].data_type = NULLARC_AIR_NIR_FC_TYPE_BOOL;
    specs[1].byte_size = 1u;
    specs[0].index = specs[1].index; id.fc_specs=specs; id.fc_spec_count=2;
    CHECK(nvmtl_air_nir_cache_compute_key(&id, &key_b) != NVMTL_ISA_OK);

    uint8_t air = 0u;
    nvmtl_air_strict_compile_result_t result;
    memset(&result, 0, sizeof result);
    specs[0].index = 0u; specs[1].index = 1u;
    specs[0].data_type = NULLARC_AIR_NIR_FC_TYPE_UINT32; specs[0].byte_size = 8u;
    CHECK(nvmtl_air_strict_compile_expected_fc(&air, 1u, NVMTL_AIR_GATEWAY_STAGE_COMPUTE,
          "kernel", NULL, 0u, specs, 1u, NULL, &result) == NVMTL_AIR_NIR_ERR_UNSUPPORTED);
    nvmtl_air_strict_compile_result_free(&result);
    nullarc_air_nir_fc_spec_t valid={0}; valid.index=4; valid.data_type=NULLARC_AIR_NIR_FC_TYPE_UINT32; valid.byte_size=4;
    valid.data_type=0xffffffffu;
    CHECK(nvmtl_air_strict_compile_expected_fc(&air,1,NVMTL_AIR_GATEWAY_STAGE_COMPUTE,
          "kernel",NULL,0,&valid,1,NULL,&result)==NVMTL_AIR_NIR_ERR_UNSUPPORTED);
    nvmtl_air_strict_compile_result_free(&result);
    specs[0].byte_size = 4u; specs[0].index = 0u; specs[1].index = 0u;
    CHECK(nvmtl_air_strict_compile_expected_fc(&air, 1u, NVMTL_AIR_GATEWAY_STAGE_COMPUTE,
          "kernel", NULL, 0u, specs, 2u, NULL, &result) == NVMTL_AIR_NIR_ERR_UNSUPPORTED);
    nvmtl_air_strict_compile_result_free(&result);
    specs[0].data_type = 0xffffffffu; specs[1].index = 1u;
    CHECK(nvmtl_air_strict_compile_expected_fc(&air, 1u, NVMTL_AIR_GATEWAY_STAGE_COMPUTE,
          "kernel", NULL, 0u, specs, 1u, NULL, &result) == NVMTL_AIR_NIR_ERR_UNSUPPORTED);
    nvmtl_air_strict_compile_result_free(&result);
    CHECK(nvmtl_air_strict_compile_expected_fc(&air, 1u, NVMTL_AIR_GATEWAY_STAGE_COMPUTE,
          "kernel", NULL, 0u, NULL, 1u, NULL, &result) == NVMTL_AIR_NIR_ERR_UNSUPPORTED);
    nvmtl_air_strict_compile_result_free(&result);
    specs[0].data_type=NULLARC_AIR_NIR_FC_TYPE_UINT32; specs[0].byte_size=0;
    CHECK(nvmtl_air_strict_compile_expected_fc(&air,1,NVMTL_AIR_GATEWAY_STAGE_COMPUTE,"kernel",NULL,0,specs,1,NULL,&result)==NVMTL_AIR_NIR_ERR_UNSUPPORTED);
    nvmtl_air_strict_compile_result_free(&result);
    specs[0].byte_size=33;
    CHECK(nvmtl_air_strict_compile_expected_fc(&air,1,NVMTL_AIR_GATEWAY_STAGE_COMPUTE,"kernel",NULL,0,specs,1,NULL,&result)==NVMTL_AIR_NIR_ERR_UNSUPPORTED);
    nvmtl_air_strict_compile_result_free(&result);
    CHECK(nvmtl_air_strict_compile_expected_fc(&air,1,NVMTL_AIR_GATEWAY_STAGE_COMPUTE,"kernel",NULL,0,specs,NULLARC_AIR_NIR_MAX_FC_SPECS+1u,NULL,&result)==NVMTL_AIR_NIR_ERR_UNSUPPORTED);
    nvmtl_air_strict_compile_result_free(&result);
    nvsc_fixture_t vs, ps; make_nvsc(&vs,NVMTL_AIR_NVSC_STAGE_VERTEX,1,"vs"); make_nvsc(&ps,NVMTL_AIR_NVSC_STAGE_FRAGMENT,1,"ps");
    nvmtl_air_render_pipeline_t *pipeline=NULL; char err[256];
    nvsc_fixture_t badvs=vs; put32(badvs.data+NVMTL_AIR_NVSC_OFF_GFX_VS_PARAM_EXPORTS,0);
    CHECK(nvmtl_air_render_pipeline_create(badvs.data,badvs.len,ps.data,ps.len,&pipeline,err,sizeof err)!=NVMTL_AIR_RENDER_OK); CHECK(pipeline==NULL);
    nvsc_fixture_t badps=ps; put32(badps.data+NVMTL_AIR_NVSC_OFF_FEATURE_FLAGS,0);
    CHECK(nvmtl_air_render_pipeline_create(vs.data,vs.len,badps.data,badps.len,&pipeline,err,sizeof err)!=NVMTL_AIR_RENDER_OK); CHECK(pipeline==NULL);
    badvs=vs; put32(badvs.data+NVMTL_AIR_NVSC_OFF_GFX_ATTR_RING_SGPR,3);
    CHECK(nvmtl_air_render_pipeline_create(badvs.data,badvs.len,ps.data,ps.len,&pipeline,err,sizeof err)!=NVMTL_AIR_RENDER_OK); CHECK(pipeline==NULL);
    badvs=vs; put32(badvs.data+NVMTL_AIR_NVSC_OFF_BUFFER_TYPE_ALIGN,12);
    CHECK(nvmtl_air_render_pipeline_create(badvs.data,badvs.len,ps.data,ps.len,&pipeline,err,sizeof err)!=NVMTL_AIR_RENDER_OK); CHECK(pipeline==NULL);
    CHECK(nvmtl_air_render_pipeline_create(vs.data,vs.len,ps.data,ps.len,&pipeline,err,sizeof err)==NVMTL_AIR_RENDER_OK);
    if (pipeline) {
        void *target=NULL,*vertices=NULL; CHECK(posix_memalign(&target,4096,0x4000)==0); CHECK(posix_memalign(&vertices,256,128)==0);
        if(target && vertices) {
            nvmtl_air_render_capture_t *capture=NULL; CHECK(nvmtl_air_render_capture_create(&capture,err,sizeof err)==NVMTL_AIR_RENDER_OK);
            CHECK(nvmtl_air_render_capture_resource_add(capture,0x10,(uint64_t)(uintptr_t)target,0x4000)==NVMTL_AIR_RENDER_OK);
            CHECK(nvmtl_air_render_capture_resource_add(capture,0x20,(uint64_t)(uintptr_t)vertices,128)==NVMTL_AIR_RENDER_OK);
            float clear[4]={0,0,0,1}; CHECK(nvmtl_air_render_capture_begin_pass(capture,0x10,64,32,256,NVMTL_AIR_RENDER_FMT_BGRA8_UNORM,NVMTL_AIR_RENDER_LOAD_DONT_CARE,NVMTL_AIR_RENDER_STORE_STORE,clear,err,sizeof err)==NVMTL_AIR_RENDER_OK);
            CHECK(nvmtl_air_render_capture_set_pipeline(capture,pipeline,err,sizeof err)==NVMTL_AIR_RENDER_OK);
            CHECK(nvmtl_air_render_capture_resource_add(capture,0x30,UINT64_MAX-8,32)!=NVMTL_AIR_RENDER_OK);
            CHECK(nvmtl_air_render_capture_bind_buffer(capture,NVMTL_AIR_RENDER_STAGE_VERTEX,1,0x20,1,0,err,sizeof err)==NVMTL_AIR_RENDER_ERR_BIND_ALIGN);
            CHECK(nvmtl_air_render_capture_draw_count(capture)==0);
            CHECK(nvmtl_air_render_capture_bind_buffer(capture,NVMTL_AIR_RENDER_STAGE_VERTEX,1,0x20,0,128,err,sizeof err)==NVMTL_AIR_RENDER_OK);
            CHECK(nvmtl_air_render_capture_draw(capture,NVMTL_AIR_RENDER_PRIM_TRIANGLE,0,3,1,0,err,sizeof err)==NVMTL_AIR_RENDER_OK);
            nvmtl_air_render_capture_resource_release(capture,0x20);
            CHECK(nvmtl_air_render_capture_end(capture,err,sizeof err)==NVMTL_AIR_RENDER_OK); CHECK(nvmtl_air_render_capture_validate(capture,err,sizeof err)==NVMTL_AIR_RENDER_OK);
            nvmtl_air_render_draw_record_t record; CHECK(nvmtl_air_render_capture_draw_record(capture,0,&record)==NVMTL_AIR_RENDER_OK); CHECK(record.pm4_dwords>0);
            nvmtl_air_render_capture_destroy(capture);
        }
        free(target); free(vertices); nvmtl_air_render_pipeline_destroy(pipeline);
    }
    printf("p2d checks=%u\n", checks);
    puts(failures ? "p2d_fc_cache_render_closure: FAIL" : "p2d_fc_cache_render_closure: OK");
    return failures ? 1 : 0;
}
