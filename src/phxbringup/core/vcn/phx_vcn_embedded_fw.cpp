#include "phx_vcn_embedded_fw.h"
#ifdef KERNEL
#include <libkern/zlib.h>
#include <libkern/crypto/sha2.h>
#include <IOKit/IOLib.h>
#else
#include <zlib.h>
#include <CommonCrypto/CommonDigest.h>
#include <stdlib.h>
#include <string.h>
#endif
namespace phx { namespace vcn { namespace {
struct AllocState { size_t live; };
struct AllocHeader { size_t bytes; };
static constexpr size_t kZallocCap = 131072u;
voidpf zallocBounded(voidpf opaque,uInt count,uInt size){AllocState*s=static_cast<AllocState*>(opaque);if(!s||!count||!size||count>(kZallocCap-sizeof(AllocHeader))/size)return Z_NULL;const size_t bytes=static_cast<size_t>(count)*size;const size_t total=bytes+sizeof(AllocHeader);if(total>kZallocCap||s->live>kZallocCap-total)return Z_NULL;
#ifdef KERNEL
void*p=IOMalloc(total);
#else
void*p=malloc(total);
#endif
if(!p)return Z_NULL;AllocHeader*h=static_cast<AllocHeader*>(p);h->bytes=total;s->live+=total;return h+1;}
void zfreeBounded(voidpf opaque,voidpf p){if(!p)return;AllocState*s=static_cast<AllocState*>(opaque);AllocHeader*h=static_cast<AllocHeader*>(p)-1;const size_t total=h->bytes;if(s&&s->live>=total)s->live-=total;
#ifdef KERNEL
IOFree(h,total);
#else
free(h);
#endif
}
uint32_t readLe16(const uint8_t *raw,size_t offset){return static_cast<uint32_t>(raw[offset])|(static_cast<uint32_t>(raw[offset+1])<<8);}
uint32_t readLe32(const uint8_t *raw,size_t offset){return static_cast<uint32_t>(raw[offset])|(static_cast<uint32_t>(raw[offset+1])<<8)|(static_cast<uint32_t>(raw[offset+2])<<16)|(static_cast<uint32_t>(raw[offset+3])<<24);}
bool token(const char*p,size_t n,const char*s){size_t i=0;while(i<n&&s[i]&&p[i]==s[i])++i;return i==n&&s[i]=='\0';}
}
bool phx_vcn_fw_parse_payload(const uint8_t*raw,size_t rawLen,uint32_t*outPayloadOffset,uint32_t*outPayloadSize){if(outPayloadOffset)*outPayloadOffset=0;if(outPayloadSize)*outPayloadSize=0;if(!raw||!outPayloadOffset||!outPayloadSize||rawLen<32)return false;const uint32_t sizeBytes=readLe32(raw,0),headerSizeBytes=readLe32(raw,4),ipMajor=readLe16(raw,12),ipMinor=readLe16(raw,14),ucodeSizeBytes=readLe32(raw,20),ucodeArrayOffsetBytes=readLe32(raw,24);if(sizeBytes!=rawLen||headerSizeBytes<32||ipMajor!=4||ipMinor!=0||ucodeArrayOffsetBytes<headerSizeBytes||(ucodeArrayOffsetBytes&3u)!=0||ucodeSizeBytes==0||(ucodeSizeBytes&3u)!=0||static_cast<uint64_t>(ucodeArrayOffsetBytes)+ucodeSizeBytes>rawLen)return false;*outPayloadOffset=ucodeArrayOffsetBytes;*outPayloadSize=ucodeSizeBytes;return true;}
FirmwareResult phx_vcn_fw_decompress_and_verify(const uint8_t*in,size_t n,uint8_t*out,size_t expected,const uint8_t hash[32],size_t*written){if(written)*written=0;if(!in||!out||!expected||!hash||!written||n>0xffffffffu||expected>0xffffffffu)return FirmwareResult::Invalid;z_stream stream={};AllocState alloc={0};stream.zalloc=zallocBounded;stream.zfree=zfreeBounded;stream.opaque=&alloc;stream.next_in=const_cast<Bytef*>(in);stream.avail_in=static_cast<uInt>(n);stream.next_out=out;stream.avail_out=static_cast<uInt>(expected);int init=inflateInit(&stream);if(init!=Z_OK){memset(out,0,expected);return init==Z_MEM_ERROR?FirmwareResult::Allocation:FirmwareResult::Inflate;}int status=inflate(&stream,Z_FINISH);bool valid=status==Z_STREAM_END&&stream.total_out==expected&&stream.total_in==n;inflateEnd(&stream);if(!valid){memset(out,0,expected);return status==Z_STREAM_END?FirmwareResult::Size:FirmwareResult::Inflate;}uint8_t digest[32];
#ifdef KERNEL
SHA256_CTX ctx;SHA256_Init(&ctx);SHA256_Update(&ctx,out,expected);SHA256_Final(digest,&ctx);
#else
CC_SHA256(out,static_cast<CC_LONG>(expected),digest);
#endif
uint8_t diff=0;for(size_t i=0;i<32;++i)diff|=digest[i]^hash[i];if(diff){memset(out,0,expected);return FirmwareResult::Hash;}*written=expected;return FirmwareResult::Ok;}
RescueArgs PhxVcnAutoBootPolicy::parseArgs(const char*args){RescueArgs a{};if(!args)return a;while(*args){while(*args==' ')++args;const char*p=args;while(*args&&*args!=' ')++args;size_t n=static_cast<size_t>(args-p);if(token(p,n,"-phxoff"))a.phxOff=true;else if(token(p,n,"-phxbringupoff"))a.bringupOff=true;else if(token(p,n,"-phxselfstart_off"))a.bringupOff=true;else if(token(p,n,"-phxvcn_off"))a.vcnOff=true;else if(token(p,n,"-phxvcn_gpuvm_off"))a.gpuVmOff=true;else if(token(p,n,"-phxvcn_bar0"))a.bar0=true;}return a;}
BootAction PhxVcnAutoBootPolicy::begin(bool embedded,const RescueArgs&a,AutoBootState*s)const{if(!s)return BootAction::Suppressed;if(s->staged)return BootAction::AlreadyStaged;if(s->attempted||s->failed||a.phxOff||a.bringupOff||a.vcnOff)return BootAction::Suppressed;if(!embedded)return BootAction::StubFallback;s->attempted=true;++s->attempts;s->useBar0=a.bar0;return BootAction::Stage;}
void PhxVcnAutoBootPolicy::complete(AutoBootState*s,bool ok,bool gpuReady,bool gpuFault)const{if(!s)return;if(!ok){fail(s);return;}s->staged=true;s->videoToolbox=true;s->gpuVm=!s->useBar0&&gpuReady&&!gpuFault;if(gpuFault)s->useBar0=true;}
void PhxVcnAutoBootPolicy::fail(AutoBootState*s)const{if(!s)return;s->attempted=true;s->failed=true;s->videoToolbox=false;s->gpuVm=false;}
}}
