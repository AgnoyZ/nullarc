; SPDX-License-Identifier: MIT
; Synthetic B-29 depthwiseConv_3x3 shape: a pointer phi merges two distinct
; Function-storage allocas and stores through (and reloads from) the merged
; pointer. Vulkan forbids pointer OpPhi in Function storage, so the translator
; emits an integer arm-tag phi plus tag-guarded stores and tag-selected loads.
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32"
target triple = "air64_v28-apple-macosx26.7.0"

define void @b29_two_allocas_store_phi(ptr addrspace(1) %out, i32 %cond) {
entry:
  %a = alloca float, align 4
  %b = alloca float, align 4
  store float 1.0, ptr %a, align 4
  store float 2.0, ptr %b, align 4
  %c = icmp ne i32 %cond, 0
  br i1 %c, label %use_a, label %use_b
use_a:
  br label %join
use_b:
  br label %join
join:
  %slot = phi ptr [ %a, %use_a ], [ %b, %use_b ]
  store float 9.0, ptr %slot, align 4
  %v = load float, ptr %slot, align 4
  store float %v, ptr addrspace(1) %out, align 4
  ret void
}

!air.kernel = !{!0}
!0 = !{ptr @b29_two_allocas_store_phi, !1, !2}
!1 = !{!3, !4}
!2 = !{}
!3 = !{i32 0, !"air.buffer", !"air.arg_type_name", !"float", !"air.arg_name", !"out"}
!4 = !{i32 1, !"air.arg_type_name", !"uint", !"air.arg_name", !"cond"}
