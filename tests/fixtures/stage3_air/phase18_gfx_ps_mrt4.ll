; Hand-written synthetic AIR fragment shader: Phase 18 MRT4 export (col_format 0x4444, cb_mask 0xFFFF).
;
; SPDX-License-Identifier: MIT

target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f16:16:16-f32:32:32"
target triple = "air64-apple-macosx15.0.0"

define <{ <4 x float>, <4 x float>, <4 x float>, <4 x float> }> @phase18_gfx_ps_mrt4(<2 x float> %uv) {
entry:
  %u = extractelement <2 x float> %uv, i64 0
  %v = extractelement <2 x float> %uv, i64 1
  %r0 = insertelement <4 x float> undef, float %u, i64 0
  %r1 = insertelement <4 x float> %r0, float %v, i64 1
  %r2 = insertelement <4 x float> %r1, float 0.000000e+00, i64 2
  %r3 = insertelement <4 x float> %r2, float 1.000000e+00, i64 3
  %g0 = fsub fast float 1.000000e+00, %u
  %a0 = insertelement <4 x float> undef, float %g0, i64 0
  %a1 = insertelement <4 x float> %a0, float %v, i64 1
  %a2 = insertelement <4 x float> %a1, float 0.000000e+00, i64 2
  %a3 = insertelement <4 x float> %a2, float 1.000000e+00, i64 3
  %b0 = fsub fast float 1.000000e+00, %v
  %b1 = insertelement <4 x float> undef, float %b0, i64 0
  %b2 = insertelement <4 x float> %b1, float %u, i64 1
  %b3 = insertelement <4 x float> %b2, float 0.000000e+00, i64 2
  %b4 = insertelement <4 x float> %b3, float 1.000000e+00, i64 3
  %c0 = fmul fast float %u, 5.000000e-01
  %c1 = insertelement <4 x float> undef, float %c0, i64 0
  %c2 = insertelement <4 x float> %c1, float %c0, i64 1
  %c3 = insertelement <4 x float> %c2, float %c0, i64 2
  %c4 = insertelement <4 x float> %c3, float 1.000000e+00, i64 3
  %o0 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float> }> undef, <4 x float> %r3, 0
  %o1 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float> }> %o0, <4 x float> %a3, 1
  %o2 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float> }> %o1, <4 x float> %b4, 2
  %o3 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float> }> %o2, <4 x float> %c4, 3
  ret <{ <4 x float>, <4 x float>, <4 x float>, <4 x float> }> %o3
}

!air.fragment = !{!0}
!0 = !{ptr @phase18_gfx_ps_mrt4, !1, !2}
!1 = !{!3, !4, !5, !6}
!2 = !{!7}
!3 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4", !"air.arg_name", !"rt0"}
!4 = !{!"air.render_target", i32 1, i32 0, !"air.arg_type_name", !"float4", !"air.arg_name", !"rt1"}
!5 = !{!"air.render_target", i32 2, i32 0, !"air.arg_type_name", !"float4", !"air.arg_name", !"rt2"}
!6 = !{!"air.render_target", i32 3, i32 0, !"air.arg_type_name", !"float4", !"air.arg_name", !"rt3"}
!7 = !{i32 0, !"air.fragment_input", !"air.center", !"air.perspective", !"air.arg_type_name", !"float2", !"air.arg_name", !"uv"}
