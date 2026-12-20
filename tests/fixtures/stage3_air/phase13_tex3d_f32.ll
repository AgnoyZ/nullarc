; Hand-written synthetic AIR compute module: Phase 13 texture3d sample/write/resinfo fixture.
; Exercises texture3d<float, access::sample> and access::write bindings with a sampler and
; air.sample_texture_3d.v4f32 / air.write_texture_3d.v4f32 / width-height-depth / mip-level queries.
; Compiles cleanly in the frontend and dylib; the runtime loader keeps texture3d fail-closed.
;
; SPDX-License-Identifier: MIT

target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f16:16:16-f32:32:32"
target triple = "air64-apple-macosx15.0.0"

declare { <4 x float>, i8 } @air.sample_texture_3d.v4f32(ptr addrspace(1), ptr addrspace(2), <3 x float>, i1, <3 x i32>, i1, float, float, i32)
declare void @air.write_texture_3d.v4f32(ptr addrspace(1), <3 x i32>, <4 x float>, i32, i32)
declare i32 @air.get_width_texture_3d(ptr addrspace(1), i32)
declare i32 @air.get_height_texture_3d(ptr addrspace(1), i32)
declare i32 @air.get_depth_texture_3d(ptr addrspace(1), i32)
declare i32 @air.get_num_mip_levels_texture_3d(ptr addrspace(1))

define void @phase13_tex3d_f32(ptr addrspace(1) %src, ptr addrspace(2) %smp, ptr addrspace(1) %dst, <3 x i32> %gid) {
entry:
  %gx = extractelement <3 x i32> %gid, i64 0
  %gy = extractelement <3 x i32> %gid, i64 1
  %gz = extractelement <3 x i32> %gid, i64 2
  %fx = uitofp i32 %gx to float
  %fy = uitofp i32 %gy to float
  %fz = uitofp i32 %gz to float
  %u = fmul fast float %fx, 6.250000e-02
  %v = fmul fast float %fy, 6.250000e-02
  %w = fmul fast float %fz, 6.250000e-02
  %uvw0 = insertelement <3 x float> undef, float %u, i64 0
  %uvw1 = insertelement <3 x float> %uvw0, float %v, i64 1
  %uvw = insertelement <3 x float> %uvw1, float %w, i64 2
  %s = call { <4 x float>, i8 } @air.sample_texture_3d.v4f32(ptr addrspace(1) %src, ptr addrspace(2) %smp, <3 x float> %uvw, i1 true, <3 x i32> zeroinitializer, i1 false, float 0.000000e+00, float 0.000000e+00, i32 0)
  %sv = extractvalue { <4 x float>, i8 } %s, 0
  %wd = call i32 @air.get_width_texture_3d(ptr addrspace(1) %src, i32 0)
  %ht = call i32 @air.get_height_texture_3d(ptr addrspace(1) %src, i32 0)
  %dp = call i32 @air.get_depth_texture_3d(ptr addrspace(1) %src, i32 0)
  %ml = call i32 @air.get_num_mip_levels_texture_3d(ptr addrspace(1) %src)
  %sum0 = add i32 %wd, %ht
  %sum1 = add i32 %sum0, %dp
  %sum = add i32 %sum1, %ml
  %fsum = uitofp i32 %sum to float
  %vc = insertelement <4 x float> undef, float %fsum, i64 0
  %vc1 = insertelement <4 x float> %vc, float %fsum, i64 1
  %vc2 = insertelement <4 x float> %vc1, float %fsum, i64 2
  %vc3 = insertelement <4 x float> %vc2, float %fsum, i64 3
  %out = fadd fast <4 x float> %sv, %vc3
  call void @air.write_texture_3d.v4f32(ptr addrspace(1) %dst, <3 x i32> %gid, <4 x float> %out, i32 0, i32 0)
  ret void
}

!air.kernel = !{!0}
!0 = !{ptr @phase13_tex3d_f32, !1, !2}
!1 = !{}
!2 = !{!3, !4, !5, !6}
!3 = !{i32 0, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.sample", !"air.arg_type_name", !"texture3d<float, access::sample>", !"air.arg_name", !"src"}
!4 = !{i32 1, !"air.sampler", !"air.location_index", i32 0, i32 1, !"air.arg_type_name", !"sampler", !"air.arg_name", !"smp"}
!5 = !{i32 2, !"air.texture", !"air.location_index", i32 1, i32 1, !"air.write", !"air.arg_type_name", !"texture3d<float, access::write>", !"air.arg_name", !"dst"}
!6 = !{i32 3, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint3", !"air.arg_name", !"gid"}
