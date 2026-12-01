// SPDX-License-Identifier: MIT
// Freestanding atomics for phx_core, built on the compiler's __atomic_* builtins only.
//
// Why not <stdatomic.h> or std::atomic: core/ must compile identically as a user-space test under
// -fsanitize=thread (where the TSan runtime must SEE every atomic to model it) and as a kernel object under
// -mkernel -fapple-kext -nostdinc (where no C or C++ standard header is available). The __atomic_* builtins are
// the one interface both sides share, and clang lowers TSan-instrumented __atomic_* calls to the runtime's
// atomic entry points, so TSan sees them.
//
// Memory orders: the live kext uses plain OSAtomic / volatile accesses. We keep the two orders the hardware
// paths need and nothing more: Relaxed (counters, flag publication already ordered by a mutex) and AcqRel
// (the lock-free gpuRetired() reader pattern: an entry is written before `tail` moves past it).
// The __atomic_* builtins take volatile-qualified pointers as they are: no reinterpret_cast is needed (and a cast
// to a non-volatile pointer would be rejected as casting away a qualifier under -Werror).

#pragma once

#include <stdint.h>

namespace phx {

enum class Order : int { Relaxed = 0, Acquire = 1, Release = 2, AcqRel = 3 };

namespace detail {
inline int orderFlag(Order o) {
    switch (o) {
    case Order::Relaxed: return __ATOMIC_RELAXED;
    case Order::Acquire: return __ATOMIC_ACQUIRE;
    case Order::Release: return __ATOMIC_RELEASE;
    case Order::AcqRel:  return __ATOMIC_ACQ_REL;
    }
    return __ATOMIC_RELAXED;
}
} // namespace detail

// ---- 32-bit -------------------------------------------------------------------------------------------------

inline int32_t  atomic_load_i32(const volatile int32_t *p, Order o = Order::Relaxed) {
    return __atomic_load_n(p, detail::orderFlag(o));
}
inline void     atomic_store_i32(volatile int32_t *p, int32_t v, Order o = Order::Relaxed) {
    __atomic_store_n(p, v, detail::orderFlag(o));
}
inline int32_t  atomic_add_i32(volatile int32_t *p, int32_t v) {
    return __atomic_add_fetch(p, v, __ATOMIC_ACQ_REL);
}
inline int32_t  atomic_fetch_add_i32(volatile int32_t *p, int32_t v) {
    return __atomic_fetch_add(p, v, __ATOMIC_ACQ_REL);
}
inline bool     atomic_cas_i32(volatile int32_t *p, int32_t expected, int32_t desired) {
    return __atomic_compare_exchange_n(p, &expected, desired, false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}

// ---- 64-bit -------------------------------------------------------------------------------------------------

inline int64_t  atomic_load_i64(const volatile int64_t *p, Order o = Order::Relaxed) {
    return __atomic_load_n(p, detail::orderFlag(o));
}
inline void     atomic_store_i64(volatile int64_t *p, int64_t v, Order o = Order::Relaxed) {
    __atomic_store_n(p, v, detail::orderFlag(o));
}
inline int64_t  atomic_add_i64(volatile int64_t *p, int64_t v) {
    return __atomic_add_fetch(p, v, __ATOMIC_ACQ_REL);
}
inline int64_t  atomic_fetch_add_i64(volatile int64_t *p, int64_t v) {
    return __atomic_fetch_add(p, v, __ATOMIC_ACQ_REL);
}
inline bool     atomic_cas_i64(volatile int64_t *p, int64_t expected, int64_t desired) {
    return __atomic_compare_exchange_n(p, &expected, desired, false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}

// ---- pointer (used by the shell for one-shot service/symbol caching) -----------------------------------------

inline void    *atomic_load_ptr(void *volatile *p, Order o = Order::Acquire) {
    return __atomic_load_n(p, detail::orderFlag(o));
}
inline bool     atomic_cas_ptr(void *volatile *p, void *expected, void *desired) {
    return __atomic_compare_exchange_n(p, &expected, desired, false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}

// ---- compiler / CPU fences (the only ones core/ needs; the CLFLUSH/WC sequences live in os_iface) -----------

inline void atomic_compiler_fence() { __asm__ __volatile__("" ::: "memory"); }
inline void atomic_mfence()         { __asm__ __volatile__("mfence" ::: "memory"); }
inline void atomic_sfence()         { __asm__ __volatile__("sfence" ::: "memory"); }

} // namespace phx
