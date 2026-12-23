; Hand-written synthetic AIR vertex shader: Phase 18 VS texture binding layout contract.
; Samples a texture2d with explicit LOD (vertex stage has no implicit derivatives) and exports position plus
; a varying. VS USER_DATA layout is Set-0 descriptor table(2) + attribute ring(4) = 6 SGPRs.
;
; SPDX-License-Identifier: MIT

target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f16:16:16-f32:32:32"
target triple = "air64-apple-macosx15.0.0"

declare { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1), ptr addrspace(2), <2 x float>, i1, <2 x i32>, i1, float, float, i32)

define <{ <4 x float>, <2 x float> }> @phase18_gfx_vs_tex2d(ptr addrspace(1) %tex, ptr addrspace(2) %samp, i32 %vid) {
entry:
  %vif = uitofp i32 %vid to float
  %u = fmul fast float %vif, 1.000000e-02
  %uv0 = insertelement <2 x float> undef, float %u, i64 0
  %uv = insertelement <2 x float> %uv0, float %u, i64 1
  %s = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %tex, ptr addrspace(2) %samp, <2 x float> %uv, i1 false, <2 x i32> zeroinitializer, i1 true, float 0.000000e+00, float 0.000000e+00, i32 0)
  %t = extractvalue { <4 x float>, i8 } %s, 0
  %tx = extractelement <4 x float> %t, i64 0
  %ty = extractelement <4 x float> %t, i64 1
  %p0 = insertelement <4 x float> undef, float %tx, i64 0
  %p1 = insertelement <4 x float> %p0, float %ty, i64 1
  %p2 = insertelement <4 x float> %p1, float 0.000000e+00, i64 2
  %p3 = insertelement <4 x float> %p2, float 1.000000e+00, i64 3
  %uvv0 = insertelement <2 x float> undef, float %u, i64 0
  %uvv1 = insertelement <2 x float> %uvv0, float %tx, i64 1
  %r0 = insertvalue <{ <4 x float>, <2 x float> }> undef, <4 x float> %p3, 0
  %r1 = insertvalue <{ <4 x float>, <2 x float> }> %r0, <2 x float> %uvv1, 1
  ret <{ <4 x float>, <2 x float> }> %r1
}

!air.vertex = !{!0}
!0 = !{ptr @phase18_gfx_vs_tex2d, !1, !2}
!1 = !{!3, !4}
!2 = !{!5, !6, !7}
!3 = !{!"air.position", !"air.arg_type_name", !"float4", !"air.arg_name", !"position"}
!4 = !{!"air.vertex_output", !"air.arg_type_name", !"float2", !"air.arg_name", !"uv"}
!5 = !{i32 0, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.sample", !"air.arg_type_name", !"texture2d<float, access::sample>", !"air.arg_name", !"tex"}
!6 = !{i32 1, !"air.sampler", !"air.location_index", i32 0, i32 1, !"air.arg_type_name", !"sampler", !"air.arg_name", !"samp"}
!7 = !{i32 2, !"air.vertex_id", !"air.arg_type_name", !"uint", !"air.arg_name", !"vid"}
