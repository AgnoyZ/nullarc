; Hand-written synthetic AIR compute module: Phase 11 depth2d read/sample/gather lowering.
; Exercises air.read_depth_2d.i16.f32, air.gather_depth_2d.v4f32 and depth2d resinfo.
;
; SPDX-License-Identifier: MIT

target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f16:16:16-f32:32:32"
target triple = "air64-apple-macosx15.0.0"

declare { float, i8 } @air.read_depth_2d.i16.f32(ptr addrspace(1), ptr addrspace(2), i32, <2 x i16>, <2 x i16>, i16, i32)
declare { <4 x float>, i8 } @air.gather_depth_2d.v4f32(ptr addrspace(1), ptr addrspace(2), i32, <2 x float>, i1, <2 x i32>, i32, i32)
declare i32 @air.get_width_depth_2d(ptr addrspace(1), i32)
declare i32 @air.get_height_depth_2d(ptr addrspace(1), i32)
declare i32 @air.get_num_mip_levels_depth_2d(ptr addrspace(1), i32)

define void @phase11_depth2d_f32(ptr addrspace(1) %dtex, ptr addrspace(2) %smp, ptr addrspace(1) %out, <2 x i32> %gid) {
entry:
  %gx = extractelement <2 x i32> %gid, i64 0
  %gy = extractelement <2 x i32> %gid, i64 1
  %t = trunc i32 %gx to i16
  %b = trunc i32 %gy to i16
  %ci0 = insertelement <2 x i16> undef, i16 %t, i64 0
  %ci = insertelement <2 x i16> %ci0, i16 %b, i64 1
  %rd = call { float, i8 } @air.read_depth_2d.i16.f32(ptr addrspace(1) %dtex, ptr addrspace(2) %smp, i32 0, <2 x i16> %ci, <2 x i16> zeroinitializer, i16 0, i32 0)
  %dz = extractvalue { float, i8 } %rd, 0
  %fx = uitofp i32 %gx to float
  %fy = uitofp i32 %gy to float
  %u = fmul fast float %fx, 6.250000e-02
  %v = fmul fast float %fy, 6.250000e-02
  %uv0 = insertelement <2 x float> undef, float %u, i64 0
  %uv = insertelement <2 x float> %uv0, float %v, i64 1
  %g = call { <4 x float>, i8 } @air.gather_depth_2d.v4f32(ptr addrspace(1) %dtex, ptr addrspace(2) %smp, i32 0, <2 x float> %uv, i1 false, <2 x i32> zeroinitializer, i32 0, i32 0)
  %gv = extractvalue { <4 x float>, i8 } %g, 0
  %w = call i32 @air.get_width_depth_2d(ptr addrspace(1) %dtex, i32 0)
  %h = call i32 @air.get_height_depth_2d(ptr addrspace(1) %dtex, i32 0)
  %m = call i32 @air.get_num_mip_levels_depth_2d(ptr addrspace(1) %dtex, i32 0)
  %wh = add i32 %w, %h
  %sum = add i32 %wh, %m
  %fsum = uitofp i32 %sum to float
  %d0 = insertelement <4 x float> undef, float %dz, i64 0
  %d1 = insertelement <4 x float> %d0, float %fsum, i64 1
  %d2 = insertelement <4 x float> %d1, float %fsum, i64 2
  %d3 = insertelement <4 x float> %d2, float %fsum, i64 3
  %a0 = fadd fast <4 x float> %gv, %d3
  %row = shl i32 %gy, 4
  %idx = add i32 %row, %gx
  %idx64 = zext i32 %idx to i64
  %ptr = getelementptr inbounds <4 x float>, ptr addrspace(1) %out, i64 %idx64
  store <4 x float> %a0, ptr addrspace(1) %ptr, align 16
  ret void
}

!air.kernel = !{!0}
!0 = !{ptr @phase11_depth2d_f32, !1, !2}
!1 = !{}
!2 = !{!3, !4, !5, !6}
!3 = !{i32 0, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.read", !"air.arg_type_name", !"depth2d<float, read>", !"air.arg_name", !"dtex"}
!4 = !{i32 1, !"air.sampler", !"air.location_index", i32 0, i32 1, !"air.arg_type_name", !"sampler", !"air.arg_name", !"smp"}
!5 = !{i32 2, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"float4", !"air.arg_name", !"out"}
!6 = !{i32 3, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint2", !"air.arg_name", !"gid"}
