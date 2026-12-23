; Hand-written synthetic AIR fragment shader: Phase 18 Function Constant specialization (PS).
; Required float constant (gain) and optional float constant (bias) with MTL_FC_INIT naming. The required
; constant must be specialized; omitting the optional constant folds it to 0.0 (identical to an explicit 0).
;
; SPDX-License-Identifier: MIT

target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f16:16:16-f32:32:32"
target triple = "air64-apple-macosx15.0.0"

@fc_gain.MTL_FC_INIT_0_f = internal addrspace(2) externally_initialized constant float undef, section "air.fc_initializer", align 4
@fc_bias.MTL_FC_INIT_1_f = internal addrspace(2) externally_initialized constant float undef, section "air.fc_initializer", align 4

define <4 x float> @phase18_gfx_ps_fc(<2 x float> %uv) {
entry:
  %u = extractelement <2 x float> %uv, i64 0
  %v = extractelement <2 x float> %uv, i64 1
  %gain = load float, ptr addrspace(2) @fc_gain.MTL_FC_INIT_0_f, align 4
  %bias = load float, ptr addrspace(2) @fc_bias.MTL_FC_INIT_1_f, align 4
  %r = fadd fast float %u, %gain
  %g = fadd fast float %v, %bias
  %c0 = insertelement <4 x float> undef, float %r, i64 0
  %c1 = insertelement <4 x float> %c0, float %g, i64 1
  %c2 = insertelement <4 x float> %c1, float %gain, i64 2
  %c3 = insertelement <4 x float> %c2, float %bias, i64 3
  ret <4 x float> %c3
}

!air.fragment = !{!0}
!0 = !{ptr @phase18_gfx_ps_fc, !1, !2}
!1 = !{!3}
!2 = !{!4}
!3 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4", !"air.arg_name", !"color"}
!4 = !{i32 0, !"air.fragment_input", !"air.center", !"air.perspective", !"air.arg_type_name", !"float2", !"air.arg_name", !"uv"}
!5 = !{ptr addrspace(2) @fc_gain.MTL_FC_INIT_0_f, !"float", !"gain", i32 0, i1 true}
!6 = !{ptr addrspace(2) @fc_bias.MTL_FC_INIT_1_f, !"float", !"bias", i32 1, i1 false}
!air.function_constants = !{!5, !6}
