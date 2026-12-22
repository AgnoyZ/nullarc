; SPDX-License-Identifier: MIT
; Wave 11 W11-NM3 synthetic AIR fragment shader regression fixture:
; Reproduces Apple's flattened [[stage_in]] struct signature where arg 0 carries both
; !"air.position" and !"air.arg_unused". The frontend must ignore unused !"air.position"
; so ps_uses_frag_coord stays false and SPI_BARYC_CNTL remains 0x00020000 for interpolated
; fragment inputs.
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f16:16:16-f32:32:32"
target triple = "air64-apple-macosx15.0.0"

define <4 x float> @gfx_ps_unused_position(<4 x float> %position, <4 x float> %color) {
entry:
  ret <4 x float> %color
}

!air.fragment = !{!0}
!0 = !{ptr @gfx_ps_unused_position, !1, !2}
!1 = !{!3}
!2 = !{!4, !5}
!3 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4", !"air.arg_name", !"color"}
!4 = !{i32 0, !"air.position", !"air.center", !"air.no_perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"position", !"air.arg_unused"}
!5 = !{i32 1, !"air.fragment_input", !"air.center", !"air.perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"color"}
