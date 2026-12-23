; Hand-written synthetic AIR fragment shader: Phase 18 air.base_instance lowering (PS).
; A PS whose only USER_DATA word is the air.base_instance slot (user_sgprs=1, SLOT_BASE_INSTANCE size 1).
;
; SPDX-License-Identifier: MIT

target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f16:16:16-f32:32:32"
target triple = "air64-apple-macosx15.0.0"

define <4 x float> @phase18_gfx_ps_base_instance(i32 %bi) {
entry:
  %bf = uitofp i32 %bi to float
  %c0 = insertelement <4 x float> undef, float %bf, i64 0
  %c1 = insertelement <4 x float> %c0, float %bf, i64 1
  %c2 = insertelement <4 x float> %c1, float %bf, i64 2
  %c3 = insertelement <4 x float> %c2, float 1.000000e+00, i64 3
  ret <4 x float> %c3
}

!air.fragment = !{!0}
!0 = !{ptr @phase18_gfx_ps_base_instance, !1, !2}
!1 = !{!3}
!2 = !{!4}
!3 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4", !"air.arg_name", !"color"}
!4 = !{i32 0, !"air.base_instance", !"air.arg_type_name", !"uint", !"air.arg_name", !"bi"}
