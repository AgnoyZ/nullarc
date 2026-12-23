; Hand-written synthetic AIR vertex shader: Phase 18 Function Constant specialization (VS).
; Declares one required float constant (scale) and one optional bool constant (enable) using Apple's
; MTL_FC_INIT_0_f / MTL_FC_INIT_1_b naming and air.fc_initializer section. The required constant must be
; supplied via a typed FC spec; the optional constant folds to false/zero when omitted.
;
; SPDX-License-Identifier: MIT

target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f16:16:16-f32:32:32"
target triple = "air64-apple-macosx15.0.0"

@fc_scale.MTL_FC_INIT_0_f = internal addrspace(2) externally_initialized constant float undef, section "air.fc_initializer", align 4
@fc_enable.MTL_FC_INIT_1_b = internal addrspace(2) externally_initialized constant i8 undef, section "air.fc_initializer", align 1

define <4 x float> @phase18_gfx_vs_fc(i32 %vid) {
entry:
  %vf = uitofp i32 %vid to float
  %scale = load float, ptr addrspace(2) @fc_scale.MTL_FC_INIT_0_f, align 4
  %en = load i8, ptr addrspace(2) @fc_enable.MTL_FC_INIT_1_b, align 1
  %enf = uitofp i8 %en to float
  %x = fmul fast float %vf, %scale
  %y = fadd fast float %x, %enf
  %p0 = insertelement <4 x float> undef, float %y, i64 0
  %p1 = insertelement <4 x float> %p0, float %scale, i64 1
  %p2 = insertelement <4 x float> %p1, float %enf, i64 2
  %p3 = insertelement <4 x float> %p2, float 1.000000e+00, i64 3
  ret <4 x float> %p3
}

!air.vertex = !{!0}
!0 = !{ptr @phase18_gfx_vs_fc, !1, !2}
!1 = !{!3}
!2 = !{!4}
!3 = !{!"air.position", !"air.arg_type_name", !"float4", !"air.arg_name", !"position"}
!4 = !{i32 0, !"air.vertex_id", !"air.arg_type_name", !"uint", !"air.arg_name", !"vid"}
!5 = !{ptr addrspace(2) @fc_scale.MTL_FC_INIT_0_f, !"float", !"scale", i32 0, i1 true}
!6 = !{ptr addrspace(2) @fc_enable.MTL_FC_INIT_1_b, !"bool", !"enable", i32 1, i1 false}
!air.function_constants = !{!5, !6}
