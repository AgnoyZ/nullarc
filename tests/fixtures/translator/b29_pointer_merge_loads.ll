; SPDX-License-Identifier: MIT
; Synthetic B-29 reproducer: a pointer phi merges a function-local alloca with a
; module-scope addrspace(0) private global. LLVM sees one address space; the
; translator assigns Function to the alloca and Private to the global, and its
; pointer merge refuses the mismatch.
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32"
target triple = "air64_v28-apple-macosx26.7.0"

@g_private = internal global i32 0, align 4

define void @b29_pointer_merge(ptr addrspace(1) %out, i32 %cond) {
entry:
  %local = alloca i32, align 4
  store i32 7, ptr %local, align 4
  %c = icmp ne i32 %cond, 0
  br i1 %c, label %use_local, label %use_global
use_local:
  br label %join
use_global:
  br label %join
join:
  %slot = phi ptr [ %local, %use_local ], [ @g_private, %use_global ]
  %v = load i32, ptr %slot, align 4
  store i32 %v, ptr addrspace(1) %out, align 4
  ret void
}

!air.kernel = !{!0}
!0 = !{ptr @b29_pointer_merge, !1, !2}
!1 = !{!3, !4}
!2 = !{}
!3 = !{i32 0, !"air.buffer", !"air.arg_type_name", !"uint", !"air.arg_name", !"out"}
!4 = !{i32 1, !"air.arg_type_name", !"uint", !"air.arg_name", !"cond"}
