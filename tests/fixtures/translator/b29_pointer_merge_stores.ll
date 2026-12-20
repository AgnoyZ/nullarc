; SPDX-License-Identifier: MIT
; Synthetic B-29 store-through reproducer: a pointer phi merges a function-local
; alloca with a module-scope addrspace(0) private global and stores through the
; merged pointer. Vulkan forbids a pointer OpPhi in Function/Private storage, so
; the translator lowers the merge with an integer arm-tag phi and tag-guarded
; stores to each concrete arm pointer, emitting valid SPIR-V with no pointer phi.
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32"
target triple = "air64_v28-apple-macosx26.7.0"

@g_private = internal global i32 0, align 4

define void @b29_store_through_phi(ptr addrspace(1) %out, i32 %cond) {
entry:
  %local = alloca i32, align 4
  %c = icmp ne i32 %cond, 0
  br i1 %c, label %use_local, label %use_global
use_local:
  br label %join
use_global:
  br label %join
join:
  %slot = phi ptr [ %local, %use_local ], [ @g_private, %use_global ]
  store i32 11, ptr %slot, align 4
  %v = load i32, ptr %slot, align 4
  store i32 %v, ptr addrspace(1) %out, align 4
  ret void
}

!air.kernel = !{!0}
!0 = !{ptr @b29_store_through_phi, !1, !2}
!1 = !{!3, !4}
!2 = !{}
!3 = !{i32 0, !"air.buffer", !"air.arg_type_name", !"uint", !"air.arg_name", !"out"}
!4 = !{i32 1, !"air.arg_type_name", !"uint", !"air.arg_name", !"cond"}
