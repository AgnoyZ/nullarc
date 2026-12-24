; Hand-written synthetic AIR fragment shader: Wave 18B (Item 272) multi-function-constant module.
; Two required constants (index 0 bool, index 1 float) plus two optional constants (index 2 int32,
; index 3 float4). Required constants must be specialized; omitted optional constants fold deterministically
; to zero/false. Each constant feeds a distinct output lane so partial specialization is observable.
;
; SPDX-License-Identifier: MIT

target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f16:16:16-f32:32:32"
target triple = "air64-apple-macosx15.0.0"

@fc_enable.MTL_FC_INIT_0_b = internal addrspace(2) externally_initialized constant i8 undef, section "air.fc_initializer", align 1
@fc_scale.MTL_FC_INIT_1_f = internal addrspace(2) externally_initialized constant float undef, section "air.fc_initializer", align 4
@fc_bias.MTL_FC_INIT_2_i = internal addrspace(2) externally_initialized constant i32 undef, section "air.fc_initializer", align 4
@fc_tint.MTL_FC_INIT_3_v4 = internal addrspace(2) externally_initialized constant <4 x float> undef, section "air.fc_initializer", align 16

define <4 x float> @phase18_gfx_ps_fc_multi(<2 x float> %uv) {
entry:
  %u = extractelement <2 x float> %uv, i64 0
  %en = load i8, ptr addrspace(2) @fc_enable.MTL_FC_INIT_0_b, align 1
  %scl = load float, ptr addrspace(2) @fc_scale.MTL_FC_INIT_1_f, align 4
  %bias = load i32, ptr addrspace(2) @fc_bias.MTL_FC_INIT_2_i, align 4
  %tnt = load <4 x float>, ptr addrspace(2) @fc_tint.MTL_FC_INIT_3_v4, align 16
  %enb = icmp ne i8 %en, 0
  %enfs = uitofp i1 %enb to float
  %biasf = sitofp i32 %bias to float
  %r = fmul fast float %u, %scl
  %r0 = fadd fast float %r, %enfs
  %r1 = fadd fast float %r0, %biasf
  %q0 = insertelement <4 x float> undef, float %r1, i64 0
  %q1 = insertelement <4 x float> %q0, float %scl, i64 1
  %q2 = insertelement <4 x float> %q1, float %biasf, i64 2
  %q3 = insertelement <4 x float> %q2, float 1.000000e+00, i64 3
  %res = fadd fast <4 x float> %q3, %tnt
  ret <4 x float> %res
}

!air.fragment = !{!0}
!0 = !{ptr @phase18_gfx_ps_fc_multi, !1, !2}
!1 = !{!3}
!2 = !{!4}
!3 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4", !"air.arg_name", !"color"}
!4 = !{i32 0, !"air.fragment_input", !"air.center", !"air.perspective", !"air.arg_type_name", !"float2", !"air.arg_name", !"uv"}
!5 = !{ptr addrspace(2) @fc_enable.MTL_FC_INIT_0_b, !"bool", !"enable", i32 0, i1 true}
!6 = !{ptr addrspace(2) @fc_scale.MTL_FC_INIT_1_f, !"float", !"scale", i32 1, i1 true}
!7 = !{ptr addrspace(2) @fc_bias.MTL_FC_INIT_2_i, !"int", !"bias", i32 2, i1 false}
!8 = !{ptr addrspace(2) @fc_tint.MTL_FC_INIT_3_v4, !"float4", !"tint", i32 3, i1 false}
!air.function_constants = !{!5, !6, !7, !8}
