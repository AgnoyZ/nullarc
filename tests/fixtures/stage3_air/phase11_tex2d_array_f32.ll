; Hand-written synthetic AIR compute module: Phase 11 2D-array texture lowering.
; Exercises air.sample_texture_2d_array, air.read_texture_2d_array,
; air.write_texture_2d_array, air.gather_texture_2d_array and 2D-array resinfo.
;
; SPDX-License-Identifier: MIT

target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f16:16:16-f32:32:32"
target triple = "air64-apple-macosx15.0.0"

declare { <4 x float>, i8 } @air.sample_texture_2d_array.v4f32(ptr addrspace(1), ptr addrspace(2), <2 x float>, i32, i1, <2 x i32>, i1, float, float, i32)
declare { <4 x float>, i8 } @air.read_texture_2d_array.v4f32(ptr addrspace(1), ptr addrspace(2), <2 x i32>, i32, <2 x i32>, i32, i32)
declare void @air.write_texture_2d_array.v4f32(ptr addrspace(1), <2 x i32>, i32, <4 x float>, i32, i32)
declare { <4 x float>, i8 } @air.gather_texture_2d_array.v4f32(ptr addrspace(1), ptr addrspace(2), <2 x float>, i32, i1, <2 x i32>, i32, i32)
declare i32 @air.get_width_texture_2d_array(ptr addrspace(1), i32)
declare i32 @air.get_height_texture_2d_array(ptr addrspace(1), i32)
declare i32 @air.get_array_size_texture_2d_array(ptr addrspace(1))
declare i32 @air.get_num_mip_levels_texture_2d_array(ptr addrspace(1), i32)

define void @phase11_tex2d_array_f32(ptr addrspace(1) %src, ptr addrspace(2) %smp, ptr addrspace(1) %dst, <2 x i32> %gid) {
entry:
  %gx = extractelement <2 x i32> %gid, i64 0
  %gy = extractelement <2 x i32> %gid, i64 1
  %fx = uitofp i32 %gx to float
  %fy = uitofp i32 %gy to float
  %u = fmul fast float %fx, 6.250000e-02
  %v = fmul fast float %fy, 6.250000e-02
  %uv0 = insertelement <2 x float> undef, float %u, i64 0
  %uv = insertelement <2 x float> %uv0, float %v, i64 1
  %s = call { <4 x float>, i8 } @air.sample_texture_2d_array.v4f32(ptr addrspace(1) %src, ptr addrspace(2) %smp, <2 x float> %uv, i32 0, i1 false, <2 x i32> zeroinitializer, i1 true, float 0.000000e+00, float 0.000000e+00, i32 0)
  %sv = extractvalue { <4 x float>, i8 } %s, 0
  %r = call { <4 x float>, i8 } @air.read_texture_2d_array.v4f32(ptr addrspace(1) %src, ptr addrspace(2) %smp, <2 x i32> %gid, i32 1, <2 x i32> zeroinitializer, i32 0, i32 0)
  %rv = extractvalue { <4 x float>, i8 } %r, 0
  %g = call { <4 x float>, i8 } @air.gather_texture_2d_array.v4f32(ptr addrspace(1) %src, ptr addrspace(2) %smp, <2 x float> %uv, i32 1, i1 false, <2 x i32> zeroinitializer, i32 0, i32 0)
  %gv = extractvalue { <4 x float>, i8 } %g, 0
  %w = call i32 @air.get_width_texture_2d_array(ptr addrspace(1) %src, i32 0)
  %h = call i32 @air.get_height_texture_2d_array(ptr addrspace(1) %src, i32 0)
  %l = call i32 @air.get_array_size_texture_2d_array(ptr addrspace(1) %src)
  %m = call i32 @air.get_num_mip_levels_texture_2d_array(ptr addrspace(1) %src, i32 0)
  %wh = add i32 %w, %h
  %lm = add i32 %l, %m
  %sum = add i32 %wh, %lm
  %fsum = uitofp i32 %sum to float
  %vc = insertelement <4 x float> undef, float %fsum, i64 0
  %vc1 = insertelement <4 x float> %vc, float %fsum, i64 1
  %vc2 = insertelement <4 x float> %vc1, float %fsum, i64 2
  %vc3 = insertelement <4 x float> %vc2, float %fsum, i64 3
  %a0 = fadd fast <4 x float> %sv, %rv
  %a1 = fadd fast <4 x float> %a0, %gv
  %a2 = fadd fast <4 x float> %a1, %vc3
  call void @air.write_texture_2d_array.v4f32(ptr addrspace(1) %dst, <2 x i32> %gid, i32 0, <4 x float> %a2, i32 0, i32 0)
  ret void
}

!air.kernel = !{!0}
!0 = !{ptr @phase11_tex2d_array_f32, !1, !2}
!1 = !{}
!2 = !{!3, !4, !5, !6}
!3 = !{i32 0, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.sample", !"air.arg_type_name", !"texture2d_array<float, access::sample>", !"air.arg_name", !"src"}
!4 = !{i32 1, !"air.sampler", !"air.location_index", i32 0, i32 1, !"air.arg_type_name", !"sampler", !"air.arg_name", !"smp"}
!5 = !{i32 2, !"air.texture", !"air.location_index", i32 1, i32 1, !"air.write", !"air.arg_type_name", !"texture2d_array<float, access::write>", !"air.arg_name", !"dst"}
!6 = !{i32 3, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint2", !"air.arg_name", !"gid"}
