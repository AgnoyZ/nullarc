; A zero-parameter kernel cannot write through an unbound global pointer.
target triple = "air64_v28-apple-macosx26.7.0"
define void @empty_k() {
entry:
  store i32 1, ptr addrspace(1) @unbound_global, align 4
  ret void
}
!air.kernel = !{!0}
!0 = !{ptr @empty_k, !1, !2}
!1 = !{}
!2 = !{}
