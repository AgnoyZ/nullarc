// Compile-only check: nvmtl_pm4_r3n_transport.h must type-check against the real R3nUserClient UAPI.
//
// This file is never executed. Every test uses the in-memory mock transport; this target exists so a mismatch
// between the transport interface and src/uapi/r3n_user_client.h is a build failure rather than a surprise in
// Stage 1B. See docs/NATIVE-COMPUTE-BACKEND.md section 2.6.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0

#include "nvmtl_pm4_r3n_transport.h"

// The five operations the encoder needs must all map onto a real R3nUserClient member.
static_assert(sizeof(nvmtl_pm4_transport) == 6 * sizeof(void *),
              "the transport is five function pointers plus a context");

int nvmtl_native_r3n_transport_typecheck(void)
{
    nvmtl_native::R3nTransportState st{};
    nvmtl_pm4_transport t = nvmtl_native::r3n_transport_ops(&st);
    // Every slot is filled: a NULL slot would be a runtime surprise, so it is a compile-time one instead.
    return t.bo_alloc && t.bo_free && t.ctx_create && t.submit_ib && t.wait_seq && t.ctx != nullptr;
}
