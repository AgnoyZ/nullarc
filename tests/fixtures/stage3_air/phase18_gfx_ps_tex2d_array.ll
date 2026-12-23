; Hand-written synthetic AIR fragment shader: Phase 18 texture2d_array sampling in the fragment stage.
; Exercises air.sample_texture_2d_array (implicit LOD is_lod=false and explicit LOD is_lod=true) plus
; air.get_array_size_texture_2d_array, exporting the sum to MRT0.
;
; SPDX-License-Identifier: MIT

target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f16:16:16-f32:32:32"
target triple = "air64-apple-macosx15.0.0"

declare { <4 x float>, i8 } @air.sample_texture_2d_array.v4f32(ptr addrspace(1), ptr addrspace(2), <2 x float>, i32, i1, <2 x i32>, i1, float, float, i32)
declare i32 @air.get_array_size_texture_2d_array(ptr addrspace(1))

define <4 x float> @phase18_gfx_ps_tex2d_array(<2 x float> %uv, ptr addrspace(1) %tex, ptr addrspace(2) %samp) {
entry:
  %s0 = call { <4 x float>, i8 } @air.sample_texture_2d_array.v4f32(ptr addrspace(1) %tex, ptr addrspace(2) %samp, <2 x float> %uv, i32 0, i1 false, <2 x i32> zeroinitializer, i1 false, float 0.000000e+00, float 0.000000e+00, i32 0)
  %a = extractvalue { <4 x float>, i8 } %s0, 0
  %s1 = call { <4 x float>, i8 } @air.sample_texture_2d_array.v4f32(ptr addrspace(1) %tex, ptr addrspace(2) %samp, <2 x float> %uv, i32 1, i1 false, <2 x i32> zeroinitializer, i1 true, float 2.500000e+00, float 0.000000e+00, i32 0)
  %b = extractvalue { <4 x float>, i8 } %s1, 0
  %n = call i32 @air.get_array_size_texture_2d_array(ptr addrspace(1) %tex)
  %nf = sitofp i32 %n to float
  %sum = fadd fast <4 x float> %a, %b
  %c0 = insertelement <4 x float> undef, float %nf, i64 0
  %c1 = insertelement <4 x float> %c0, float %nf, i64 1
  %c2 = insertelement <4 x float> %c1, float %nf, i64 2
  %c3 = insertelement <4 x float> %c2, float %nf, i64 3
  %out = fadd fast <4 x float> %sum, %c3
  ret <4 x float> %out
}

!air.fragment = !{!0}
!0 = !{ptr @phase18_gfx_ps_tex2d_array, !1, !2}
!1 = !{!3}
!2 = !{!4, !5, !6}
!3 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4", !"air.arg_name", !"color"}
!4 = !{i32 0, !"air.fragment_input", !"air.center", !"air.perspective", !"air.arg_type_name", !"float2", !"air.arg_name", !"uv"}
!5 = !{i32 1, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.sample", !"air.arg_type_name", !"texture2d_array<float, access::sample>", !"air.arg_name", !"tex"}
!6 = !{i32 2, !"air.sampler", !"air.location_index", i32 0, i32 1, !"air.arg_type_name", !"sampler", !"air.arg_name", !"samp"}
