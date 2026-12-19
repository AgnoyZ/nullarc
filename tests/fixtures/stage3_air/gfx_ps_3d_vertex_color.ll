; Hand-written synthetic AIR fragment shader: 3D interpolated vertex color export (gfx_ps_3d_vertex_color).
; Interpolates attr0 (PERSP_CENTER_ENA=0x2) and exports RGBA to MRT0 (FRAG_RESULT_DATA0).
;
; SPDX-License-Identifier: MIT

target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f16:16:16-f32:32:32"
target triple = "air64-apple-macosx15.0.0"

define <4 x float> @gfx_ps_3d_vertex_color(<4 x float> %color) {
entry:
  ret <4 x float> %color
}

!air.fragment = !{!0}
!0 = !{ptr @gfx_ps_3d_vertex_color, !1, !2}
!1 = !{!3}
!2 = !{!4}
!3 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4", !"air.arg_name", !"color"}
!4 = !{i32 0, !"air.fragment_input", !"air.center", !"air.perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"color"}
