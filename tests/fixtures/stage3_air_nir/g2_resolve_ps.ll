; SPDX-License-Identifier: MIT
; Wave 14 W14-NM1 synthetic AIR fragment shader for the native G2 4x MSAA resolve pass.
; Reads the four linear sample-split MSAA planes through four Set-0 2D T# descriptors with
; texelFetch (air.read_texture_2d) and outputs the exact 1/4 box-filter average.
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f16:16:16-f32:32:32"
target triple = "air64-apple-macosx15.0.0"

declare i32 @air.get_width_texture_2d(ptr addrspace(1), i32)
declare i32 @air.get_height_texture_2d(ptr addrspace(1), i32)
declare { <4 x float>, i8 } @air.read_texture_2d.v4f32(ptr addrspace(1), ptr addrspace(2), <2 x i32>, <2 x i32>, i32, i32)

define <4 x float> @g2_resolve_ps(<2 x float> %uv, ptr addrspace(1) %t0, ptr addrspace(1) %t1, ptr addrspace(1) %t2, ptr addrspace(1) %t3) {
entry:
  %w = call i32 @air.get_width_texture_2d(ptr addrspace(1) %t0, i32 0)
  %h = call i32 @air.get_height_texture_2d(ptr addrspace(1) %t0, i32 0)
  %u = extractelement <2 x float> %uv, i64 0
  %v = extractelement <2 x float> %uv, i64 1
  %wf = uitofp i32 %w to float
  %hf = uitofp i32 %h to float
  %sx = fmul float %u, %wf
  %sy = fmul float %v, %hf
  %ix = fptoui float %sx to i32
  %iy = fptoui float %sy to i32
  %c0 = insertelement <2 x i32> undef, i32 %ix, i64 0
  %coord = insertelement <2 x i32> %c0, i32 %iy, i64 1
  %r0 = call { <4 x float>, i8 } @air.read_texture_2d.v4f32(ptr addrspace(1) %t0, ptr addrspace(2) null, <2 x i32> %coord, <2 x i32> zeroinitializer, i32 0, i32 0)
  %p0 = extractvalue { <4 x float>, i8 } %r0, 0
  %r1 = call { <4 x float>, i8 } @air.read_texture_2d.v4f32(ptr addrspace(1) %t1, ptr addrspace(2) null, <2 x i32> %coord, <2 x i32> zeroinitializer, i32 0, i32 0)
  %p1 = extractvalue { <4 x float>, i8 } %r1, 0
  %r2 = call { <4 x float>, i8 } @air.read_texture_2d.v4f32(ptr addrspace(1) %t2, ptr addrspace(2) null, <2 x i32> %coord, <2 x i32> zeroinitializer, i32 0, i32 0)
  %p2 = extractvalue { <4 x float>, i8 } %r2, 0
  %r3 = call { <4 x float>, i8 } @air.read_texture_2d.v4f32(ptr addrspace(1) %t3, ptr addrspace(2) null, <2 x i32> %coord, <2 x i32> zeroinitializer, i32 0, i32 0)
  %p3 = extractvalue { <4 x float>, i8 } %r3, 0
  %s01 = fadd fast <4 x float> %p0, %p1
  %s23 = fadd fast <4 x float> %p2, %p3
  %sum = fadd fast <4 x float> %s01, %s23
  %avg = fmul fast <4 x float> %sum, <float 2.500000e-01, float 2.500000e-01, float 2.500000e-01, float 2.500000e-01>
  ret <4 x float> %avg
}

!air.fragment = !{!0}
!0 = !{ptr @g2_resolve_ps, !1, !2}
!1 = !{!3}
!2 = !{!4, !5, !6, !7, !8}
!3 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4", !"air.arg_name", !"color"}
!4 = !{i32 0, !"air.fragment_input", !"air.center", !"air.perspective", !"air.arg_type_name", !"float2", !"air.arg_name", !"uv"}
!5 = !{i32 1, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.read", !"air.arg_type_name", !"texture2d<float, access::read>", !"air.arg_name", !"t0"}
!6 = !{i32 2, !"air.texture", !"air.location_index", i32 1, i32 1, !"air.read", !"air.arg_type_name", !"texture2d<float, access::read>", !"air.arg_name", !"t1"}
!7 = !{i32 3, !"air.texture", !"air.location_index", i32 2, i32 1, !"air.read", !"air.arg_type_name", !"texture2d<float, access::read>", !"air.arg_name", !"t2"}
!8 = !{i32 4, !"air.texture", !"air.location_index", i32 3, i32 1, !"air.read", !"air.arg_type_name", !"texture2d<float, access::read>", !"air.arg_name", !"t3"}
