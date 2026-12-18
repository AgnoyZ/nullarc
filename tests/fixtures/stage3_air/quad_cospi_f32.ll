; Hand-written synthetic AIR compute module: cospi + quad broadcast (quad_cospi_f32).
; Exercises air.cospi.f32, air.sinpi.f32, air.quad_broadcast.f32, and air.quad_shuffle_xor.f32.
;
; SPDX-License-Identifier: MIT

target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f16:16:16-f32:32:32"
target triple = "air64-apple-macosx15.0.0"

declare float @air.cospi.f32(float)
declare float @air.sinpi.f32(float)
declare float @air.quad_broadcast.f32(float, i16)
declare float @air.quad_shuffle_xor.f32(float, i16)

define void @quad_cospi_f32(ptr addrspace(1) %in, ptr addrspace(1) %out, i32 %gid) {
entry:
  %idx64 = zext i32 %gid to i64
  %ap = getelementptr inbounds float, ptr addrspace(1) %in, i64 %idx64
  %x = load float, ptr addrspace(1) %ap, align 4
  %c = call fast float @air.cospi.f32(float %x)
  %s = call fast float @air.sinpi.f32(float %x)
  %qb = call float @air.quad_broadcast.f32(float %c, i16 0)
  %qx = call float @air.quad_shuffle_xor.f32(float %s, i16 1)
  %sum = fadd fast float %qb, %qx
  %op = getelementptr inbounds float, ptr addrspace(1) %out, i64 %idx64
  store float %sum, ptr addrspace(1) %op, align 4
  ret void
}

!air.kernel = !{!0}
!0 = !{ptr @quad_cospi_f32, !1, !2}
!1 = !{}
!2 = !{!3, !4, !5}
!3 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_name", !"float", !"air.arg_name", !"in"}
!4 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_name", !"float", !"air.arg_name", !"out"}
!5 = !{i32 2, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"gid"}
