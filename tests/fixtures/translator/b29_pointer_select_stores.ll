; SPDX-License-Identifier: MIT
; Synthetic B-29 pointer-select reproducer: an LLVM `select i1` picks between a
; Function-storage alloca and a Private-storage module global, and the selected
; pointer is stored through and loaded from. The translator must lower this to
; guarded stores and direct loads without an invalid pointer select/phi.
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32"
target triple = "air64_v28-apple-macosx26.7.0"

@g_priv = internal global float 0.0, align 4

define void @b29_select_store(ptr addrspace(1) %out, i32 %cond) {
entry:
  %loc = alloca float, align 4
  store float 1.0, ptr %loc, align 4
  %c = icmp ne i32 %cond, 0
  %p = select i1 %c, ptr %loc, ptr @g_priv
  store float 42.0, ptr %p, align 4
  %v = load float, ptr %p, align 4
  store float %v, ptr addrspace(1) %out, align 4
  ret void
}

!air.kernel = !{!0}
!0 = !{ptr @b29_select_store, !1, !2}
!1 = !{!3, !4}
!2 = !{}
!3 = !{i32 0, !"air.buffer", !"air.arg_type_name", !"float", !"air.arg_name", !"out"}
!4 = !{i32 1, !"air.arg_type_name", !"uint", !"air.arg_name", !"cond"}
