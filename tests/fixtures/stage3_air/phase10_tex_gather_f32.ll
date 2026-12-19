; Hand-written synthetic AIR compute module: Phase 10 2D texture gather + get_read_sampler lowering.
; Exercises air.get_read_sampler and air.gather_texture_2d.v4f32 (tg4) into a device buffer.
;
; SPDX-License-Identifier: MIT

target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f16:16:16-f32:32:32"
target triple = "air64-apple-macosx15.0.0"

declare ptr addrspace(2) @air.get_read_sampler(ptr addrspace(1))
declare { <4 x float>, i8 } @air.gather_texture_2d.v4f32(ptr addrspace(1), ptr addrspace(2), <2 x float>, <2 x i32>, i32)

define void @phase10_tex_gather_f32(ptr addrspace(1) %src, ptr addrspace(2) %smp, ptr addrspace(1) %out, <2 x i32> %gid) {
entry:
  %rs = call ptr addrspace(2) @air.get_read_sampler(ptr addrspace(1) %src)
  %gx = extractelement <2 x i32> %gid, i64 0
  %gy = extractelement <2 x i32> %gid, i64 1
  %fx = uitofp i32 %gx to float
  %fy = uitofp i32 %gy to float
  %u = fmul fast float %fx, 6.250000e-02
  %v = fmul fast float %fy, 6.250000e-02
  %uv0 = insertelement <2 x float> undef, float %u, i64 0
  %uv = insertelement <2 x float> %uv0, float %v, i64 1
  %g = call { <4 x float>, i8 } @air.gather_texture_2d.v4f32(ptr addrspace(1) %src, ptr addrspace(2) %smp, <2 x float> %uv, <2 x i32> zeroinitializer, i32 0)
  %px = extractvalue { <4 x float>, i8 } %g, 0
  %v0 = extractelement <4 x float> %px, i64 0
  %row = shl i32 %gy, 4
  %idx = add i32 %row, %gx
  %idx64 = zext i32 %idx to i64
  %ptr = getelementptr inbounds float, ptr addrspace(1) %out, i64 %idx64
  store float %v0, ptr addrspace(1) %ptr, align 4
  ret void
}

!air.kernel = !{!0}
!0 = !{ptr @phase10_tex_gather_f32, !1, !2}
!1 = !{}
!2 = !{!3, !4, !5, !6}
!3 = !{i32 0, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.sample", !"air.arg_type_name", !"texture2d<float, access::sample>", !"air.arg_name", !"src"}
!4 = !{i32 1, !"air.sampler", !"air.location_index", i32 0, i32 1, !"air.arg_type_name", !"sampler", !"air.arg_name", !"smp"}
!5 = !{i32 2, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"float", !"air.arg_name", !"out"}
!6 = !{i32 3, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint2", !"air.arg_name", !"gid"}
