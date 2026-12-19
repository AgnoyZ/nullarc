; Hand-written synthetic AIR fragment shader: Phase 12 three render target MRT3 export.
; Writes MRT0 base color, MRT1 complementary color, and MRT2 derived mix into
; FRAG_RESULT_DATA0..DATA2. Compiled SPI metadata expects col_format 0x444, cb_mask 0xFFF.
;
; SPDX-License-Identifier: MIT

target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f16:16:16-f32:32:32"
target triple = "air64-apple-macosx15.0.0"

define <{ <4 x float>, <4 x float>, <4 x float> }> @phase12_gfx_ps_mrt3(<4 x float> %color) {
entry:
  %r = extractelement <4 x float> %color, i64 0
  %g = extractelement <4 x float> %color, i64 1
  %b = extractelement <4 x float> %color, i64 2

  %ir = fsub fast float 1.000000e+00, %r
  %ig = fsub fast float 1.000000e+00, %g
  %ib = fsub fast float 1.000000e+00, %b
  %a0 = insertelement <4 x float> undef, float %ir, i64 0
  %a1 = insertelement <4 x float> %a0, float %ig, i64 1
  %a2 = insertelement <4 x float> %a1, float %ib, i64 2
  %aux1 = insertelement <4 x float> %a2, float 1.000000e+00, i64 3

  %mr = fmul fast float %r, 5.000000e-01
  %mg = fmul fast float %g, 5.000000e-01
  %mb = fmul fast float %b, 5.000000e-01
  %c0 = insertelement <4 x float> undef, float %mr, i64 0
  %c1 = insertelement <4 x float> %c0, float %mg, i64 1
  %c2 = insertelement <4 x float> %c1, float %mb, i64 2
  %aux2 = insertelement <4 x float> %c2, float 5.000000e-01, i64 3

  %r0 = insertvalue <{ <4 x float>, <4 x float>, <4 x float> }> undef, <4 x float> %color, 0
  %r1 = insertvalue <{ <4 x float>, <4 x float>, <4 x float> }> %r0, <4 x float> %aux1, 1
  %r2 = insertvalue <{ <4 x float>, <4 x float>, <4 x float> }> %r1, <4 x float> %aux2, 2
  ret <{ <4 x float>, <4 x float>, <4 x float> }> %r2
}

!air.fragment = !{!0}
!0 = !{ptr @phase12_gfx_ps_mrt3, !1, !2}
!1 = !{!3, !4, !5}
!2 = !{!6}
!3 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4", !"air.arg_name", !"color"}
!4 = !{!"air.render_target", i32 1, i32 0, !"air.arg_type_name", !"float4", !"air.arg_name", !"aux1"}
!5 = !{!"air.render_target", i32 2, i32 0, !"air.arg_type_name", !"float4", !"air.arg_name", !"aux2"}
!6 = !{i32 0, !"air.fragment_input", !"air.center", !"air.perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"color"}
