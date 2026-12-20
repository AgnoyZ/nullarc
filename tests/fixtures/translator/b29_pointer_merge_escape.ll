; SPDX-License-Identifier: MIT
; Synthetic B-29 escaping-use negative control: the mixed Function/Private
; pointer phi is converted to an integer address via ptrtoint, which no Vulkan
; storage class can represent. The translator must fail closed with the
; pointer-merge storage-mismatch diagnostic rather than emit invalid SPIR-V.
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32"
target triple = "air64_v28-apple-macosx26.7.0"

@g_priv = internal global i32 0, align 4

define void @b29_escape_phi(ptr addrspace(1) %out, i32 %cond) {
entry:
  %loc = alloca i32, align 4
  %c = icmp ne i32 %cond, 0
  br i1 %c, label %use_local, label %use_global
use_local:
  br label %join
use_global:
  br label %join
join:
  %slot = phi ptr [ %loc, %use_local ], [ @g_priv, %use_global ]
  %addr = ptrtoint ptr %slot to i64
  %lo = trunc i64 %addr to i32
  store i32 %lo, ptr addrspace(1) %out, align 4
  ret void
}

!air.kernel = !{!0}
!0 = !{ptr @b29_escape_phi, !1, !2}
!1 = !{!3, !4}
!2 = !{}
!3 = !{i32 0, !"air.buffer", !"air.arg_type_name", !"uint", !"air.arg_name", !"out"}
!4 = !{i32 1, !"air.arg_type_name", !"uint", !"air.arg_name", !"cond"}
