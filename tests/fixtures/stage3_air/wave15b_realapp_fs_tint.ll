; Hand-written synthetic AIR fragment shader (Wave 15B Item 264): real-app `ui_color_fs` shape.
; `VOut in [[stage_in]]` flattened into an unused [[position]] plus two interpolated varyings (color VAR0,
; uv VAR1 marked air.arg_unused as Apple's compiler does for unread stage_in members), and
; `constant Tint &t [[buffer(0)]]` multiplied into the interpolated vertex color. Exports MRT0.
;
; SPDX-License-Identifier: MIT

target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f16:16:16-f32:32:32"
target triple = "air64-apple-macosx15.0.0"

define <4 x float> @wave15b_realapp_fs_tint(<4 x float> %pos, <4 x float> %color, <2 x float> %uv, ptr addrspace(2) readonly align 16 %t) {
entry:
  %tint = load <4 x float>, ptr addrspace(2) %t, align 16
  %out = fmul fast <4 x float> %color, %tint
  ret <4 x float> %out
}

!air.fragment = !{!0}
!0 = !{ptr @wave15b_realapp_fs_tint, !1, !2}
!1 = !{!3}
!2 = !{!4, !5, !6, !7}
!3 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4", !"air.arg_name", !"color"}
!4 = !{i32 0, !"air.position", !"air.center", !"air.no_perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"pos", !"air.arg_unused"}
!5 = !{i32 1, !"air.fragment_input", !"air.center", !"air.perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"color"}
!6 = !{i32 2, !"air.fragment_input", !"air.center", !"air.perspective", !"air.arg_type_name", !"float2", !"air.arg_name", !"uv", !"air.arg_unused"}
!7 = !{i32 3, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"tint", !"air.arg_name", !"t"}
