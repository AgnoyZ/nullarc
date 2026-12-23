; Hand-written synthetic AIR fragment shader: Phase 18 air.point_coord lowering.
; Uses a perspective-interpolated UV varying plus air.point_coord (float2) and exports the mix to MRT0.
; The point_coord argument is allocated its own PS input slot after the varying with PT_SPRITE_TEX(1).
;
; SPDX-License-Identifier: MIT

target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f16:16:16-f32:32:32"
target triple = "air64-apple-macosx15.0.0"

define <4 x float> @phase18_gfx_ps_point_coord(<2 x float> %uv, <2 x float> %pc) {
entry:
  %u = extractelement <2 x float> %uv, i64 0
  %v = extractelement <2 x float> %uv, i64 1
  %px = extractelement <2 x float> %pc, i64 0
  %py = extractelement <2 x float> %pc, i64 1
  %r = fadd fast float %u, %px
  %g = fadd fast float %v, %py
  %c0 = insertelement <4 x float> undef, float %r, i64 0
  %c1 = insertelement <4 x float> %c0, float %g, i64 1
  %c2 = insertelement <4 x float> %c1, float %px, i64 2
  %c3 = insertelement <4 x float> %c2, float %py, i64 3
  ret <4 x float> %c3
}

!air.fragment = !{!0}
!0 = !{ptr @phase18_gfx_ps_point_coord, !1, !2}
!1 = !{!3}
!2 = !{!4, !5}
!3 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4", !"air.arg_name", !"color"}
!4 = !{i32 0, !"air.fragment_input", !"air.center", !"air.perspective", !"air.arg_type_name", !"float2", !"air.arg_name", !"uv"}
!5 = !{i32 1, !"air.point_coord", !"air.arg_type_name", !"float2", !"air.arg_name", !"pc"}
