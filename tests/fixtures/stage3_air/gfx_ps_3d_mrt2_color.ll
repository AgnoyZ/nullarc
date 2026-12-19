; Hand-written synthetic AIR fragment shader: 3D dual-render-target MRT2 export (gfx_ps_3d_mrt2_color).
; Interpolates attr0 (PERSP_CENTER_ENA=0x2), exports color to MRT0 (FRAG_RESULT_DATA0) and the
; complementary (1-r, 1-g, 1-b, 1) auxiliary color to MRT1 (FRAG_RESULT_DATA1).
; Compiled SPI metadata: spi_shader_col_format = 0x44 (FP16_ABGR << 0 | FP16_ABGR << 4), cb_shader_mask = 0xFF.
;
; SPDX-License-Identifier: MIT

target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f16:16:16-f32:32:32"
target triple = "air64-apple-macosx15.0.0"

define <{ <4 x float>, <4 x float> }> @gfx_ps_3d_mrt2_color(<4 x float> %color) {
entry:
  %r = extractelement <4 x float> %color, i64 0
  %g = extractelement <4 x float> %color, i64 1
  %b = extractelement <4 x float> %color, i64 2
  %inv_r = fsub fast float 1.000000e+00, %r
  %inv_g = fsub fast float 1.000000e+00, %g
  %inv_b = fsub fast float 1.000000e+00, %b

  %a0 = insertelement <4 x float> undef, float %inv_r, i64 0
  %a1 = insertelement <4 x float> %a0, float %inv_g, i64 1
  %a2 = insertelement <4 x float> %a1, float %inv_b, i64 2
  %aux = insertelement <4 x float> %a2, float 1.000000e+00, i64 3

  %r0 = insertvalue <{ <4 x float>, <4 x float> }> undef, <4 x float> %color, 0
  %r1 = insertvalue <{ <4 x float>, <4 x float> }> %r0, <4 x float> %aux, 1
  ret <{ <4 x float>, <4 x float> }> %r1
}

!air.fragment = !{!0}
!0 = !{ptr @gfx_ps_3d_mrt2_color, !1, !2}
!1 = !{!3, !4}
!2 = !{!5}
!3 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4", !"air.arg_name", !"color"}
!4 = !{!"air.render_target", i32 1, i32 0, !"air.arg_type_name", !"float4", !"air.arg_name", !"aux"}
!5 = !{i32 0, !"air.fragment_input", !"air.center", !"air.perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"color"}
