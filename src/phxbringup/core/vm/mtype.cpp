// SPDX-License-Identifier: MIT
// vm/mtype.cpp — the one MTYPE policy of the driver. Every PTE the live kext writes is one of three flag sets
// (kPteSysFlags, kPteLocalRwFlags, kPteLocalReadFlags), all carrying MTYPE 4, plus a byte-patched "& ~(7<<48)"
// for the uncached variants. phx_vm.h's encode() replaces them. This unit does two things:
//
//   1. it is where the live values are STATED, as static assertions against encode(): if the policy ever stops
//      reproducing what runs on the 780M today, the kernel build fails here rather than faulting on hardware;
//   2. it names the three policies the callers use, so no caller assembles flag bits by hand.
#include "phx_vm.h"

namespace phx {
namespace vm {

// ---- the live kext's constants (PhxBringup.cpp L571, PhxUmaPool.h L40-41), verbatim --------------------------------
static constexpr uint64_t kLivePteSysFlags       = 0x77ull | (4ull << 48);   // VALID SYSTEM SNOOPED EXEC READ WRITE
static constexpr uint64_t kLivePteLocalRwFlags   = 0x71ull | (4ull << 48);   // VALID EXEC READ WRITE (no SYSTEM/SNOOP)
static constexpr uint64_t kLivePteLocalReadFlags = 0x31ull | (4ull << 48);   // VALID EXEC READ

static_assert(encode(0, kSysPage)    == kLivePteSysFlags,       "encode() must reproduce the live kPteSysFlags");
static_assert(encode(0, kLocalRw)    == kLivePteLocalRwFlags,   "encode() must reproduce the live kPteLocalRwFlags");
static_assert(encode(0, kLocalRead)  == kLivePteLocalReadFlags, "encode() must reproduce the live kPteLocalReadFlags");

// What the three live policies differ by is exactly the SYSTEM and SNOOP bits (and WRITE for the read-only one):
// they share every other bit, so the encoder's fragment layout IS the live one.
static_assert((kLivePteSysFlags ^ kLivePteLocalRwFlags) == 0x6, "sys vs local: bits 1 and 2 only");
static_assert((kLivePteLocalRwFlags ^ kLivePteLocalReadFlags) == 0x40, "rw vs ro: bit 6 only");

// The encoder keeps exactly the address the GPU can address: kPtAddrMask keeps bits 12..47 and drops the page
// offset and bits 48 and up, as the live `pa & kPtAddrMask`. One assertion per property, on vectors chosen to
// isolate it (0xFEDCBA9876543000 has bits 48..59 set; 0x456789ABC123 has none above 47).
static_assert(encode(0x456789ABC123ull, kSysPage) == (0x456789ABC000ull | kLivePteSysFlags), "drops the page offset (bits 11..0)");
static_assert(encode(0xFEDCBA9876543000ull, kSysPage) == (0x0000BA9876543000ull | kLivePteSysFlags), "drops bits 48..63");
static_assert((encode(0x456789ABC000ull, kSysPage) ^ encode(0x456789ABC000ull, kLocalRw)) == 0x6,
              "the same page under two policies differs only in the policy bits");
static_assert((kLivePteSysFlags & kLivePteLocalRwFlags & kLivePteLocalReadFlags & ~0x7Full) == (4ull << 48),
              "the live flags use only bits 0..6 and 50..48");

// A readable name for a policy, for logs and tests. Never allocates.
const char *mtypeName(Mtype m) {
    switch (m) {
    case Mtype::Uc: return "UC";
    case Mtype::Nc: return "NC";
    case Mtype::Cc: return "CC";
    case Mtype::M4: return "M4";
    }
    return "?";
}

} // namespace phx::vm
} // namespace phx
