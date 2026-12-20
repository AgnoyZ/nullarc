; SPDX-License-Identifier: MIT
; Synthetic B-29 sliding-window loop: a pointer phi with a loop backedge merges
; a Function-storage alloca (entry) with a Private-storage module global
; (backedge), and each iteration loads from and stores through the merged
; pointer. The translator must emit valid SPIR-V with an integer arm-tag phi
; and no pointer phi.
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32"
target triple = "air64_v28-apple-macosx26.7.0"

@g_row = internal global float 0.0, align 4

define void @b29_loop_phi(ptr addrspace(1) %out, i32 %n) {
entry:
  %local = alloca float, align 4
  store float 1.0, ptr %local, align 4
  br label %loop
loop:
  %i = phi i32 [ 0, %entry ], [ %next, %loop ]
  %slot = phi ptr [ %local, %entry ], [ @g_row, %loop ]
  %v = load float, ptr %slot, align 4
  %v2 = fadd float %v, 1.0
  store float %v2, ptr %slot, align 4
  %next = add i32 %i, 1
  %done = icmp sge i32 %next, %n
  br i1 %done, label %exit, label %loop
exit:
  %final = load float, ptr %slot, align 4
  store float %final, ptr addrspace(1) %out, align 4
  ret void
}

!air.kernel = !{!0}
!0 = !{ptr @b29_loop_phi, !1, !2}
!1 = !{!3, !4}
!2 = !{}
!3 = !{i32 0, !"air.buffer", !"air.arg_type_name", !"float", !"air.arg_name", !"out"}
!4 = !{i32 1, !"air.arg_type_name", !"uint", !"air.arg_name", !"n"}
