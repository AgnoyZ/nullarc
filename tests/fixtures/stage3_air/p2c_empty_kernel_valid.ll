; Hand-authored zero-parameter AIR compute kernel with explicit empty argument metadata.
target triple = "air64_v28-apple-macosx26.7.0"
define void @empty_k() {
entry:
  ret void
}
!air.kernel = !{!0}
!0 = !{ptr @empty_k, !1, !2}
!1 = !{}
!2 = !{}
