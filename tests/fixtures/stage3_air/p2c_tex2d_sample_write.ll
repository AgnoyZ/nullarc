; Hand-written synthetic AIR compute module: 2D texture sample with sampler (p2c_tex2d_sample_write).
; Exercises air.sample_texture_2d.v4f32 (T# + S# descriptor bindings) and air.write_texture_2d.v4f32.
;
; SPDX-License-Identifier: MIT

target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f16:16:16-f32:32:32"
target triple = "air64-apple-macosx15.0.0"

declare { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1), ptr addrspace(2), <2 x float>, i1, <2 x i32>, i1, float, float, i32)
declare void @air.write_texture_2d.v4f32(ptr addrspace(1), <2 x i32>, <4 x float>, i32, i32)

define void @p2c_tex2d_sample_write(ptr addrspace(1) %src, ptr addrspace(2) %samp, ptr addrspace(1) %dst, <2 x i32> %gid) {
entry:
  %gx = extractelement <2 x i32> %gid, i64 0
  %gy = extractelement <2 x i32> %gid, i64 1
  %fx = uitofp i32 %gx to float
  %fy = uitofp i32 %gy to float
  %u = fmul fast float %fx, 1.562500e-02
  %v = fmul fast float %fy, 1.562500e-02
  %uv0 = insertelement <2 x float> undef, float %u, i64 0
  %uv = insertelement <2 x float> %uv0, float %v, i64 1
  %smp = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %src, ptr addrspace(2) %samp, <2 x float> %uv, i1 false, <2 x i32> zeroinitializer, i1 true, float 0.000000e+00, float 0.000000e+00, i32 0)
  %px = extractvalue { <4 x float>, i8 } %smp, 0
  call void @air.write_texture_2d.v4f32(ptr addrspace(1) %dst, <2 x i32> %gid, <4 x float> %px, i32 0, i32 0)
  ret void
}

!air.kernel = !{!0}
!0 = !{ptr @p2c_tex2d_sample_write, !1, !2}
!1 = !{}
!2 = !{!3, !4, !5, !6}
!3 = !{i32 0, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.sample", !"air.arg_type_name", !"texture2d<float, access::sample>", !"air.arg_name", !"src"}
!4 = !{i32 1, !"air.sampler", !"air.location_index", i32 0, i32 1, !"air.arg_type_name", !"sampler", !"air.arg_name", !"samp"}
!5 = !{i32 2, !"air.texture", !"air.location_index", i32 1, i32 1, !"air.write", !"air.arg_type_name", !"texture2d<float, access::write>", !"air.arg_name", !"dst"}
!6 = !{i32 3, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint2", !"air.arg_name", !"gid"}
