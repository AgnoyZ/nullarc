; Missing argument-list metadata is rejected.
target triple = "air64_v28-apple-macosx26.7.0"
define void @empty_k() {
entry:
  ret void
}
!air.kernel = !{!0}
!0 = !{ptr @empty_k, !1}
!1 = !{}
