; Hand-written synthetic AIR fragment shader: solid RGBA constant-buffer fill (gfx_ps_solid_color).
; Reads a float4 color from constant buffer addrspace(2) and exports MRT0 (FRAG_RESULT_DATA0).
;
; SPDX-License-Identifier: MIT

target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f16:16:16-f32:32:32"
target triple = "air64-apple-macosx15.0.0"

define <4 x float> @gfx_ps_solid_color(ptr addrspace(2) readonly align 16 %color_buf) {
entry:
  %rgba = load <4 x float>, ptr addrspace(2) %color_buf, align 16
  ret <4 x float> %rgba
}

!air.fragment = !{!0}
!0 = !{ptr @gfx_ps_solid_color, !1, !2}
!1 = !{!3}
!2 = !{!4}
!3 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4", !"air.arg_name", !"color"}
!4 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 16, !"air.arg_type_name", !"float4", !"air.arg_name", !"color_buf"}
