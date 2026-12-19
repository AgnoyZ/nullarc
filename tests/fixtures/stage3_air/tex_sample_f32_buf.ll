; Hand-written synthetic AIR compute module: tex_sample_f32 (2D texture T# + sampler S# -> device float buffer).
; Matches tools/native_compute_metal_e2e.mm tex_sample_f32 signature:
;   texture2d<float, access::sample> src [[texture(0)]], sampler smp [[sampler(0)]],
;   device float *out [[buffer(0)]], uint2 gid
;
; SPDX-License-Identifier: MIT

target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f16:16:16-f32:32:32"
target triple = "air64-apple-macosx15.0.0"

declare { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1), ptr addrspace(2), <2 x float>, i1, <2 x i32>, i1, float, float, i32)

define void @tex_sample_f32(ptr addrspace(1) %src, ptr addrspace(2) %smp, ptr addrspace(1) %out, <2 x i32> %gid) {
entry:
  %gx = extractelement <2 x i32> %gid, i64 0
  %gy = extractelement <2 x i32> %gid, i64 1
  %okx = icmp ult i32 %gx, 16
  %oky = icmp ult i32 %gy, 16
  %ok = and i1 %okx, %oky
  br i1 %ok, label %body, label %exit

body:
  %fx = uitofp i32 %gx to float
  %fy = uitofp i32 %gy to float
  %hx = fadd fast float %fx, 5.000000e-01
  %hy = fadd fast float %fy, 5.000000e-01
  %u = fmul fast float %hx, 6.250000e-02
  %v = fmul fast float %hy, 6.250000e-02
  %uv0 = insertelement <2 x float> undef, float %u, i64 0
  %uv = insertelement <2 x float> %uv0, float %v, i64 1
  %res = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %src, ptr addrspace(2) %smp, <2 x float> %uv, i1 false, <2 x i32> zeroinitializer, i1 true, float 0.000000e+00, float 0.000000e+00, i32 0)
  %px = extractvalue { <4 x float>, i8 } %res, 0
  %val = extractelement <4 x float> %px, i64 0
  %row = shl i32 %gy, 4
  %idx = add i32 %row, %gx
  %idx64 = zext i32 %idx to i64
  %ptr = getelementptr inbounds float, ptr addrspace(1) %out, i64 %idx64
  store float %val, ptr addrspace(1) %ptr, align 4
  br label %exit

exit:
  ret void
}

!air.kernel = !{!0}
!0 = !{ptr @tex_sample_f32, !1, !2}
!1 = !{}
!2 = !{!3, !4, !5, !6}
!3 = !{i32 0, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.sample", !"air.arg_type_name", !"texture2d<float, access::sample>", !"air.arg_name", !"src"}
!4 = !{i32 1, !"air.sampler", !"air.location_index", i32 0, i32 1, !"air.arg_type_name", !"sampler", !"air.arg_name", !"smp"}
!5 = !{i32 2, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"float", !"air.arg_name", !"out"}
!6 = !{i32 3, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint2", !"air.arg_name", !"gid"}
