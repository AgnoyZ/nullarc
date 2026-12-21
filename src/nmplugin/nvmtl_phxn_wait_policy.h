/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_phxn_wait_policy.h - the ONE rule for the WAITSEQ timeout argument (Wave 8B RC3, Item 221).
 *
 * PHXN_SEL_WAITSEQ treats a zero timeout as a NON-BLOCKING QUERY: doWaitSeq() returns immediately and never
 * records a budget timeout (PhxNativeClient.cpp: "a zero-timeout call is a query, not a failed submission").
 * The live C transport already preserved it (nvmtl_phxn_c_wait_seq passes timeout_ns unchanged). The probe-only
 * C++ transport historically rewrote 0 to PHXN_WAIT_CAP_NS (2 s), turning a query into a blocking wait and a
 * latent miscount; this helper is shared so that conversion can never come back.
 */
#ifndef NVMTL_PHXN_WAIT_POLICY_H
#define NVMTL_PHXN_WAIT_POLICY_H

#include <stdint.h>

/* Return the timeout to hand PHXN_SEL_WAITSEQ. 0 stays 0 (query); every other value is passed through and the
 * kernel caps it at PHXN_WAIT_CAP_NS itself. */
static inline uint64_t nvmtl_phxn_wait_timeout_ns(uint64_t timeout_ns)
{
    return timeout_ns;
}

#endif /* NVMTL_PHXN_WAIT_POLICY_H */
