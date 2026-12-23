; Hand-written synthetic AIR fragment shader: Phase 18 air.point_coord-only lowering.
; No buffers/textures/varyings: PS USER_DATA is empty and SPI_PS_INPUT_CNTL_0 carries
; PT_SPRITE_TEX(1) | OFFSET(0x20) = 0x00020020 for the single point_coord input slot.
;
; SPDX-License-Identifier: MIT

target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f16:16:16-f32:32:32"
target triple = "air64-apple-macosx15.0.0"

define <4 x float> @phase18_gfx_ps_point_coord_only(<2 x float> %pc) {
entry:
  %px = extractelement <2 x float> %pc, i64 0
  %py = extractelement <2 x float> %pc, i64 1
  %c0 = insertelement <4 x float> undef, float %px, i64 0
  %c1 = insertelement <4 x float> %c0, float %py, i64 1
  %c2 = insertelement <4 x float> %c1, float 0.000000e+00, i64 2
  %c3 = insertelement <4 x float> %c2, float 1.000000e+00, i64 3
  ret <4 x float> %c3
}

!air.fragment = !{!0}
!0 = !{ptr @phase18_gfx_ps_point_coord_only, !1, !2}
!1 = !{!3}
!2 = !{!4}
!3 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4", !"air.arg_name", !"color"}
!4 = !{i32 0, !"air.point_coord", !"air.arg_type_name", !"float2", !"air.arg_name", !"pc"}
