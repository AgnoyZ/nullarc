; Hand-written synthetic AIR compute module: 2D texture read/write copy with bounds query (tex_copy_2d_f32).
; Exercises air.get_width_texture_2d, air.get_height_texture_2d, air.read_texture_2d.v4f32, air.write_texture_2d.v4f32.
;
; SPDX-License-Identifier: MIT

target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f16:16:16-f32:32:32"
target triple = "air64-apple-macosx15.0.0"

declare i32 @air.get_width_texture_2d(ptr addrspace(1), i32)
declare i32 @air.get_height_texture_2d(ptr addrspace(1), i32)
declare { <4 x float>, i8 } @air.read_texture_2d.v4f32(ptr addrspace(1), ptr addrspace(2), <2 x i32>, <2 x i32>, i32, i32)
declare void @air.write_texture_2d.v4f32(ptr addrspace(1), <2 x i32>, <4 x float>, i32, i32)

define void @tex_copy_2d_f32(ptr addrspace(1) %src, ptr addrspace(1) %dst, <2 x i32> %gid) {
entry:
  %w = call i32 @air.get_width_texture_2d(ptr addrspace(1) %src, i32 0)
  %h = call i32 @air.get_height_texture_2d(ptr addrspace(1) %src, i32 0)
  %gx = extractelement <2 x i32> %gid, i64 0
  %gy = extractelement <2 x i32> %gid, i64 1
  %okx = icmp ult i32 %gx, %w
  %oky = icmp ult i32 %gy, %h
  %ok = and i1 %okx, %oky
  br i1 %ok, label %body, label %exit

body:
  %rd = call { <4 x float>, i8 } @air.read_texture_2d.v4f32(ptr addrspace(1) %src, ptr addrspace(2) null, <2 x i32> %gid, <2 x i32> zeroinitializer, i32 0, i32 0)
  %px = extractvalue { <4 x float>, i8 } %rd, 0
  call void @air.write_texture_2d.v4f32(ptr addrspace(1) %dst, <2 x i32> %gid, <4 x float> %px, i32 0, i32 0)
  br label %exit

exit:
  ret void
}

!air.kernel = !{!0}
!0 = !{ptr @tex_copy_2d_f32, !1, !2}
!1 = !{}
!2 = !{!3, !4, !5}
!3 = !{i32 0, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.read", !"air.arg_type_name", !"texture2d<float, access::read>", !"air.arg_name", !"src"}
!4 = !{i32 1, !"air.texture", !"air.location_index", i32 1, i32 1, !"air.write", !"air.arg_type_name", !"texture2d<float, access::write>", !"air.arg_name", !"dst"}
!5 = !{i32 2, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint2", !"air.arg_name", !"gid"}
