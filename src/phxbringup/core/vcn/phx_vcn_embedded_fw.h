#pragma once
#include <stddef.h>
#include <stdint.h>
namespace phx { namespace vcn {
enum class FirmwareResult : uint8_t { Ok, Invalid, Inflate, Size, Hash, Allocation };
FirmwareResult phx_vcn_fw_decompress_and_verify(const uint8_t *zblob,size_t zlen,uint8_t *outRaw,size_t expectedRawLen,const uint8_t expectedSha256[32],size_t *outWritten);
bool phx_vcn_fw_parse_payload(const uint8_t *raw, size_t rawLen, uint32_t *outPayloadOffset, uint32_t *outPayloadSize);
struct RescueArgs { bool phxOff=false,bringupOff=false,vcnOff=false,gpuVmOff=false,bar0=false; };
struct AutoBootState { bool attempted=false,staged=false,failed=false,videoToolbox=false,gpuVm=false,useBar0=false; uint32_t attempts=0; };
enum class BootAction : uint8_t { Suppressed,Stage,AlreadyStaged,StubFallback };
class PhxVcnAutoBootPolicy { public: static RescueArgs parseArgs(const char *); BootAction begin(bool,const RescueArgs&,AutoBootState*) const; void complete(AutoBootState*,bool,bool,bool) const; void fail(AutoBootState*) const; };
}}
