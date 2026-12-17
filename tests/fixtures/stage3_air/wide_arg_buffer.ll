; SPDX-License-Identifier: MIT
;
; Stage 3 Phase 4B fixture: overflow USER_DATA argument-table ABI.
;
; Hand-written minimal synthetic module with 9 buffers (8 inputs + 1 output) and 4 scalars. The direct
; USER_DATA layout would need 9*2 + 4 = 22 words, above the 16-word dispatch-packet limit, so the front end
; must select the indirect argument-table ABI (USER_DATA[0:1] = 64-bit table GPUVA, user_sgpr = 2).
;
; Semantics, for every tid:
;   out[tid] = b0[tid] + b1[tid] + ... + b7[tid] + s0 + s1 + s2 + s3

target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32"
target triple = "air64_v28-apple-macosx26.7.0"

define void @wide_arg_buffer(ptr addrspace(1) %b0, ptr addrspace(1) %b1, ptr addrspace(1) %b2, ptr addrspace(1) %b3, ptr addrspace(1) %b4, ptr addrspace(1) %b5, ptr addrspace(1) %b6, ptr addrspace(1) %b7, ptr addrspace(1) %out, i32 %s0, i32 %s1, i32 %s2, i32 %s3, i32 %tid) {
entry:
  %idx = zext i32 %tid to i64
  %p0 = getelementptr inbounds i32, ptr addrspace(1) %b0, i64 %idx
  %v0 = load i32, ptr addrspace(1) %p0, align 4
  %p1 = getelementptr inbounds i32, ptr addrspace(1) %b1, i64 %idx
  %v1 = load i32, ptr addrspace(1) %p1, align 4
  %a1 = add i32 %v0, %v1
  %p2 = getelementptr inbounds i32, ptr addrspace(1) %b2, i64 %idx
  %v2 = load i32, ptr addrspace(1) %p2, align 4
  %a2 = add i32 %a1, %v2
  %p3 = getelementptr inbounds i32, ptr addrspace(1) %b3, i64 %idx
  %v3 = load i32, ptr addrspace(1) %p3, align 4
  %a3 = add i32 %a2, %v3
  %p4 = getelementptr inbounds i32, ptr addrspace(1) %b4, i64 %idx
  %v4 = load i32, ptr addrspace(1) %p4, align 4
  %a4 = add i32 %a3, %v4
  %p5 = getelementptr inbounds i32, ptr addrspace(1) %b5, i64 %idx
  %v5 = load i32, ptr addrspace(1) %p5, align 4
  %a5 = add i32 %a4, %v5
  %p6 = getelementptr inbounds i32, ptr addrspace(1) %b6, i64 %idx
  %v6 = load i32, ptr addrspace(1) %p6, align 4
  %a6 = add i32 %a5, %v6
  %p7 = getelementptr inbounds i32, ptr addrspace(1) %b7, i64 %idx
  %v7 = load i32, ptr addrspace(1) %p7, align 4
  %a7 = add i32 %a6, %v7
  %t0 = add i32 %a7, %s0
  %t1 = add i32 %t0, %s1
  %t2 = add i32 %t1, %s2
  %t3 = add i32 %t2, %s3
  %po = getelementptr inbounds i32, ptr addrspace(1) %out, i64 %idx
  store i32 %t3, ptr addrspace(1) %po, align 4
  ret void
}

!air.kernel = !{!0}
!0 = !{ptr @wide_arg_buffer, !1, !2}
!1 = !{!3, !4, !5, !6, !7, !8, !9, !10, !11, !12, !13, !14, !15, !16}
!2 = !{}
!3 = !{i32 0, !"air.buffer", !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"b0"}
!4 = !{i32 1, !"air.buffer", !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"b1"}
!5 = !{i32 2, !"air.buffer", !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"b2"}
!6 = !{i32 3, !"air.buffer", !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"b3"}
!7 = !{i32 4, !"air.buffer", !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"b4"}
!8 = !{i32 5, !"air.buffer", !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"b5"}
!9 = !{i32 6, !"air.buffer", !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"b6"}
!10 = !{i32 7, !"air.buffer", !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"b7"}
!11 = !{i32 8, !"air.buffer", !"air.write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"out"}
!12 = !{i32 9, !"air.arg_type_name", !"uint", !"air.arg_name", !"s0"}
!13 = !{i32 10, !"air.arg_type_name", !"uint", !"air.arg_name", !"s1"}
!14 = !{i32 11, !"air.arg_type_name", !"uint", !"air.arg_name", !"s2"}
!15 = !{i32 12, !"air.arg_type_name", !"uint", !"air.arg_name", !"s3"}
!16 = !{i32 13, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"tid"}
