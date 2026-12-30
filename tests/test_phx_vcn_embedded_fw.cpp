#include "phx_vcn_embedded_fw.h"
#include <array>
#include <CommonCrypto/CommonDigest.h>
#include <cassert>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <vector>
#include <zlib.h>
using namespace phx::vcn;
static void put16(std::vector<uint8_t>& b, size_t off, uint16_t v) { b[off] = static_cast<uint8_t>(v); b[off + 1] = static_cast<uint8_t>(v >> 8); }
static void put32(std::vector<uint8_t>& b, size_t off, uint32_t v) { for (unsigned i = 0; i < 4; ++i) b[off + i] = static_cast<uint8_t>(v >> (8 * i)); }
static std::vector<uint8_t> firmware(uint32_t total = 384, uint32_t header = 32, uint16_t major = 4, uint16_t minor = 0, uint32_t offset = 256, uint32_t payload = 128) {
    std::vector<uint8_t> b(total); put32(b, 0, total); put32(b, 4, header); put16(b, 12, major); put16(b, 14, minor); put32(b, 20, payload); put32(b, 24, offset); return b;
}
static void valid_payload() { auto b = firmware(); uint32_t off = 0, size = 0; assert(phx_vcn_fw_parse_payload(b.data(), b.size(), &off, &size)); assert(off == 256 && size == 128); }
static void invalid_payload(const std::vector<uint8_t>& b) { uint32_t off = 99, size = 99; assert(!phx_vcn_fw_parse_payload(b.data(), b.size(), &off, &size)); assert(off == 0 && size == 0); }
int main(){
valid_payload();
{ auto b=firmware(); b.resize(31); invalid_payload(b); }
{ auto b=firmware(); put32(b,0,383); invalid_payload(b); }
{ auto b=firmware(384,32,3,0); invalid_payload(b); }
{ auto b=firmware(384,31); invalid_payload(b); }
{ auto b=firmware(384,128,4,0,64,128); invalid_payload(b); }
{ auto b=firmware(384,32,4,0,257,127); invalid_payload(b); }
{ auto b=firmware(384,32,4,0,256,127); invalid_payload(b); }
{ auto b=firmware(384,32,4,0,256,0); invalid_payload(b); }
{ auto b=firmware(384,32,4,0,320,128); invalid_payload(b); }
std::ifstream file("/Library/Application Support/Nullarc/vcn_4_0_2.bin",std::ios::binary);if(file){std::vector<uint8_t> input((std::istreambuf_iterator<char>(file)),{});assert(input.size()==403856);uint32_t payloadOff=0,payloadSize=0;assert(phx_vcn_fw_parse_payload(input.data(),input.size(),&payloadOff,&payloadSize));assert(payloadOff==0x100u&&payloadSize==403600u);z_stream zs{};assert(deflateInit(&zs,9)==Z_OK);std::vector<uint8_t> blob(400000);zs.next_in=input.data();zs.avail_in=input.size();zs.next_out=blob.data();zs.avail_out=blob.size();assert(deflate(&zs,Z_FINISH)==Z_STREAM_END);blob.resize(zs.total_out);deflateEnd(&zs);uint8_t hash[32];CC_SHA256(input.data(),static_cast<CC_LONG>(input.size()),hash);std::vector<uint8_t> output(input.size());size_t written=0;assert(phx_vcn_fw_decompress_and_verify(blob.data(),blob.size(),output.data(),output.size(),hash,&written)==FirmwareResult::Ok);assert(output==input&&written==input.size());}
const uint8_t text[]={'v','c','n',' ','t','e','s','t'};uLongf blobSize=128;uint8_t blob[128];assert(compress2(blob,&blobSize,text,sizeof(text),9)==Z_OK);uint8_t hash[32];CC_SHA256(text,sizeof(text),hash);uint8_t output[sizeof(text)];size_t written=0;assert(phx_vcn_fw_decompress_and_verify(blob,blobSize,output,sizeof(output),hash,&written)==FirmwareResult::Ok);assert(written==sizeof(output));assert(written==sizeof(output));uint8_t trailing[130];for(size_t i=0;i<blobSize;++i)trailing[i]=blob[i];trailing[blobSize]=0x42;assert(phx_vcn_fw_decompress_and_verify(trailing,blobSize+1,output,sizeof(output),hash,&written)!=FirmwareResult::Ok);uint8_t badHash[32];for(unsigned i=0;i<32;++i)badHash[i]=hash[i];badHash[0]^=1;assert(phx_vcn_fw_decompress_and_verify(blob,blobSize,output,sizeof(output),badHash,&written)==FirmwareResult::Hash);for(uint8_t b:output)assert(b==0);uint8_t badAdler[128];for(size_t i=0;i<blobSize;++i)badAdler[i]=blob[i];badAdler[blobSize-1]^=1;assert(phx_vcn_fw_decompress_and_verify(badAdler,blobSize,output,sizeof(output),hash,&written)!=FirmwareResult::Ok);uint8_t small[sizeof(text)-1];assert(phx_vcn_fw_decompress_and_verify(blob,blobSize,small,sizeof(small),hash,&written)!=FirmwareResult::Ok);assert(phx_vcn_fw_decompress_and_verify(blob,blobSize-1,output,sizeof(output),hash,&written)!=FirmwareResult::Ok);
PhxVcnAutoBootPolicy policy;AutoBootState state{};RescueArgs args=PhxVcnAutoBootPolicy::parseArgs("-phxvcn_gpuvm_off");assert(policy.begin(true,args,&state)==BootAction::Stage);policy.complete(&state,true,false,false);assert(state.staged&&state.videoToolbox&&!state.gpuVm&& !state.useBar0);assert(policy.begin(true,{},&state)==BootAction::AlreadyStaged);AutoBootState suppressed{};assert(policy.begin(true,PhxVcnAutoBootPolicy::parseArgs("-phxoff -phxbringupoff -phxvcn_off"),&suppressed)==BootAction::Suppressed);AutoBootState stub{};assert(policy.begin(false,{},&stub)==BootAction::StubFallback);AutoBootState failed{};assert(policy.begin(true,{},&failed)==BootAction::Stage);policy.fail(&failed);assert(policy.begin(true,{},&failed)==BootAction::Suppressed&&failed.attempts==1);std::puts("test_phx_vcn_embedded_fw: OK");}
