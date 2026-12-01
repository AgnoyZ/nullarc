// SPDX-License-Identifier: MIT
// Status codes shared by every layer of phx_core. The IOKit shell maps these onto IOReturn in ONE place
// (phx_to_ior); core/ itself never sees IOReturn. Plain enum, fixed width, no IOKit, no STL.
#pragma once

#include <stdint.h>

namespace phx {

enum class Status : int32_t {
    Ok = 0,
    NoMemory = 1,      // a pool or the kernel is out of memory (IOReturn kIOReturnNoMemory)
    NoResources = 2,   // no handle, map slot, context or VMID (kIOReturnNoResources)
    BadArgument = 3,   // malformed request (kIOReturnBadArgument)
    NotFound = 4,      // the named object does not exist (kIOReturnNotFound)
    StaleHandle = 5,   // a handle whose slot was reused since the caller saw it (core-only; shell maps to NotFound)
    Busy = 6,          // the GPU is busy, asleep or the ring is full (kIOReturnBusy)
    Unsupported = 7,   // the request is well-formed but not implemented here (kIOReturnUnsupported)
    Faulted = 8,       // a fail-closed latch is tripped: refuse everything until reset (core-only; shell maps to IOError)
    NotReady = 9,      // the service is not up yet (kIOReturnNotReady)
    Timeout = 10,      // a bounded wait ran out (kIOReturnTimeout)
};

static_assert(sizeof(Status) == sizeof(int32_t), "phx::Status must be a 32-bit value");

// Returns a static string for logs and tests. Never allocates.
inline const char *statusName(Status s) {
    switch (s) {
    case Status::Ok:          return "Ok";
    case Status::NoMemory:    return "NoMemory";
    case Status::NoResources: return "NoResources";
    case Status::BadArgument: return "BadArgument";
    case Status::NotFound:    return "NotFound";
    case Status::StaleHandle: return "StaleHandle";
    case Status::Busy:        return "Busy";
    case Status::Unsupported: return "Unsupported";
    case Status::Faulted:     return "Faulted";
    case Status::NotReady:    return "NotReady";
    case Status::Timeout:     return "Timeout";
    }
    return "?";
}

} // namespace phx

// PHX_STATIC_ASSERT_SIZE: every struct that crosses a layer boundary (core <-> shell <-> ABI) states its size
// here so a field added on one side cannot silently change the layout on the other.
#define PHX_STATIC_ASSERT_SIZE(type, bytes) \
    static_assert(sizeof(type) == (bytes), #type " must be " #bytes " bytes: it crosses a layer boundary")
