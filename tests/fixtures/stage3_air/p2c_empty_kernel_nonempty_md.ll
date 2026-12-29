; Empty signature paired with one argument descriptor is rejected.
target triple = "air64_v28-apple-macosx26.7.0"
define void @empty_k() {
entry:
  ret void
}
!air.kernel = !{!0}
!0 = !{ptr @empty_k, !1, !2}
!1 = !{}
!2 = !{!3}
!3 = !{i32 0, !"air.buffer", !"air.address_space", i32 1, !"air.arg_type_name", !"uint*", !"air.arg_name", !"buffer"}
