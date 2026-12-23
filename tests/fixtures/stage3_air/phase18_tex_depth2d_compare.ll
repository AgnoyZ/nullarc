; Hand-written synthetic AIR compute module: Phase 18 depth2d shadow compare + resinfo.
; Exercises air.sample_compare_depth_2d.f32 (explicit LOD) and depth2d resinfo queries.
;
; SPDX-License-Identifier: MIT

target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f16:16:16-f32:32:32"
target triple = "air64-apple-macosx15.0.0"

declare { float, i8 } @air.sample_compare_depth_2d.f32(ptr addrspace(1), ptr addrspace(2), i32, <2 x float>, float, i1, <2 x i32>, i1, float, float, i32)
declare i32 @air.get_width_depth_2d(ptr addrspace(1), i32)
declare i32 @air.get_height_depth_2d(ptr addrspace(1), i32)
declare i32 @air.get_num_mip_levels_depth_2d(ptr addrspace(1), i32)

define void @phase18_tex_depth2d_compare(ptr addrspace(1) %dtex, ptr addrspace(2) %smp, ptr addrspace(1) %out, <2 x i32> %gid) {
entry:
  %gx = extractelement <2 x i32> %gid, i64 0
  %gy = extractelement <2 x i32> %gid, i64 1
  %fx = uitofp i32 %gx to float
  %fy = uitofp i32 %gy to float
  %u = fmul fast float %fx, 6.250000e-02
  %v = fmul fast float %fy, 6.250000e-02
  %uv0 = insertelement <2 x float> undef, float %u, i64 0
  %uv = insertelement <2 x float> %uv0, float %v, i64 1
  %s = call { float, i8 } @air.sample_compare_depth_2d.f32(ptr addrspace(1) %dtex, ptr addrspace(2) %smp, i32 0, <2 x float> %uv, float 5.000000e-01, i1 false, <2 x i32> zeroinitializer, i1 true, float 0.000000e+00, float 0.000000e+00, i32 0)
  %sc = extractvalue { float, i8 } %s, 0
  %w = call i32 @air.get_width_depth_2d(ptr addrspace(1) %dtex, i32 0)
  %h = call i32 @air.get_height_depth_2d(ptr addrspace(1) %dtex, i32 0)
  %m = call i32 @air.get_num_mip_levels_depth_2d(ptr addrspace(1) %dtex, i32 0)
  %wh = add i32 %w, %h
  %sum = add i32 %wh, %m
  %fs = uitofp i32 %sum to float
  %c0 = insertelement <4 x float> undef, float %sc, i64 0
  %c1 = insertelement <4 x float> %c0, float %fs, i64 1
  %c2 = insertelement <4 x float> %c1, float %fs, i64 2
  %c3 = insertelement <4 x float> %c2, float %fs, i64 3
  %row = shl i32 %gy, 4
  %idx = add i32 %row, %gx
  %idx64 = zext i32 %idx to i64
  %ptr = getelementptr inbounds <4 x float>, ptr addrspace(1) %out, i64 %idx64
  store <4 x float> %c3, ptr addrspace(1) %ptr, align 16
  ret void
}

!air.kernel = !{!0}
!0 = !{ptr @phase18_tex_depth2d_compare, !1, !2}
!1 = !{}
!2 = !{!3, !4, !5, !6}
!3 = !{i32 0, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.sample", !"air.arg_type_name", !"depth2d<float, access::sample>", !"air.arg_name", !"dtex"}
!4 = !{i32 1, !"air.sampler", !"air.location_index", i32 0, i32 1, !"air.arg_type_name", !"sampler", !"air.arg_name", !"smp"}
!5 = !{i32 2, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"float4", !"air.arg_name", !"out"}
!6 = !{i32 3, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint2", !"air.arg_name", !"gid"}
