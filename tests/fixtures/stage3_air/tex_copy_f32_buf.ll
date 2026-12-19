; Hand-written synthetic AIR compute module: tex_copy_f32 (2D texture T# read -> device float buffer).
; Matches tools/native_compute_metal_e2e.mm tex_copy_f32 signature:
;   texture2d<float, access::read> src [[texture(0)]], device float *out [[buffer(0)]], uint2 gid
;
; SPDX-License-Identifier: MIT

target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f16:16:16-f32:32:32"
target triple = "air64-apple-macosx15.0.0"

declare { <4 x float>, i8 } @air.read_texture_2d.v4f32(ptr addrspace(1), ptr addrspace(2), <2 x i32>, <2 x i32>, i32, i32)

define void @tex_copy_f32(ptr addrspace(1) %src, ptr addrspace(1) %out, <2 x i32> %gid) {
entry:
  %gx = extractelement <2 x i32> %gid, i64 0
  %gy = extractelement <2 x i32> %gid, i64 1
  %okx = icmp ult i32 %gx, 16
  %oky = icmp ult i32 %gy, 16
  %ok = and i1 %okx, %oky
  br i1 %ok, label %body, label %exit

body:
  %rd = call { <4 x float>, i8 } @air.read_texture_2d.v4f32(ptr addrspace(1) %src, ptr addrspace(2) null, <2 x i32> %gid, <2 x i32> zeroinitializer, i32 0, i32 0)
  %px = extractvalue { <4 x float>, i8 } %rd, 0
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
!0 = !{ptr @tex_copy_f32, !1, !2}
!1 = !{}
!2 = !{!3, !4, !5}
!3 = !{i32 0, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.read", !"air.arg_type_name", !"texture2d<float, access::read>", !"air.arg_name", !"src"}
!4 = !{i32 1, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"float", !"air.arg_name", !"out"}
!5 = !{i32 2, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint2", !"air.arg_name", !"gid"}
