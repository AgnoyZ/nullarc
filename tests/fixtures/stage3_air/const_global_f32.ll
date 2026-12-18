; Hand-written synthetic AIR compute module: addrspace(2) constant LUT lookup (const_global_f32).
; Exercises a module-scope addrspace(2) constant array initializer indexed dynamically by thread_position_in_grid.
;
; SPDX-License-Identifier: MIT

target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f16:16:16-f32:32:32"
target triple = "air64-apple-macosx15.0.0"

@lut_weights = internal unnamed_addr addrspace(2) constant [8 x float] [float 1.000000e+00, float 2.000000e+00, float 3.000000e+00, float 4.000000e+00, float 5.000000e+00, float 6.000000e+00, float 7.000000e+00, float 8.000000e+00], align 4

define void @const_global_f32(ptr addrspace(1) %in, ptr addrspace(1) %out, i32 %gid) {
entry:
  %lane = and i32 %gid, 7
  %lane64 = zext i32 %lane to i64
  %wptr = getelementptr inbounds [8 x float], ptr addrspace(2) @lut_weights, i64 0, i64 %lane64
  %w = load float, ptr addrspace(2) %wptr, align 4
  %idx64 = zext i32 %gid to i64
  %ap = getelementptr inbounds float, ptr addrspace(1) %in, i64 %idx64
  %av = load float, ptr addrspace(1) %ap, align 4
  %res = fmul fast float %av, %w
  %op = getelementptr inbounds float, ptr addrspace(1) %out, i64 %idx64
  store float %res, ptr addrspace(1) %op, align 4
  ret void
}

!air.kernel = !{!0}
!0 = !{ptr @const_global_f32, !1, !2}
!1 = !{}
!2 = !{!3, !4, !5}
!3 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_name", !"float", !"air.arg_name", !"in"}
!4 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_name", !"float", !"air.arg_name", !"out"}
!5 = !{i32 2, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"gid"}
