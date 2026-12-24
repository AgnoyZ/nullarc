; Hand-written synthetic AIR fragment shader: Wave 18B (Item 272) Function Constant scalar/vector type matrix (PS).
; Same seven required function constants as phase18_gfx_vs_fc_types.ll (bool, int32, uint32, float, half,
; float2, float4) folded into the RGBA output so every constant is observable in the compiled ISA.
;
; SPDX-License-Identifier: MIT

target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f16:16:16-f32:32:32"
target triple = "air64-apple-macosx15.0.0"

@fc_enable.MTL_FC_INIT_0_b = internal addrspace(2) externally_initialized constant i8 undef, section "air.fc_initializer", align 1
@fc_count.MTL_FC_INIT_1_i = internal addrspace(2) externally_initialized constant i32 undef, section "air.fc_initializer", align 4
@fc_mask.MTL_FC_INIT_2_u = internal addrspace(2) externally_initialized constant i32 undef, section "air.fc_initializer", align 4
@fc_scale.MTL_FC_INIT_3_f = internal addrspace(2) externally_initialized constant float undef, section "air.fc_initializer", align 4
@fc_gain.MTL_FC_INIT_4_h = internal addrspace(2) externally_initialized constant half undef, section "air.fc_initializer", align 2
@fc_offset.MTL_FC_INIT_5_v2 = internal addrspace(2) externally_initialized constant <2 x float> undef, section "air.fc_initializer", align 8
@fc_tint.MTL_FC_INIT_6_v4 = internal addrspace(2) externally_initialized constant <4 x float> undef, section "air.fc_initializer", align 16

define <4 x float> @phase18_gfx_ps_fc_types(<2 x float> %uv) {
entry:
  %u = extractelement <2 x float> %uv, i64 0
  %v = extractelement <2 x float> %uv, i64 1
  %en = load i8, ptr addrspace(2) @fc_enable.MTL_FC_INIT_0_b, align 1
  %cnt = load i32, ptr addrspace(2) @fc_count.MTL_FC_INIT_1_i, align 4
  %msk = load i32, ptr addrspace(2) @fc_mask.MTL_FC_INIT_2_u, align 4
  %scl = load float, ptr addrspace(2) @fc_scale.MTL_FC_INIT_3_f, align 4
  %gn = load half, ptr addrspace(2) @fc_gain.MTL_FC_INIT_4_h, align 2
  %off = load <2 x float>, ptr addrspace(2) @fc_offset.MTL_FC_INIT_5_v2, align 8
  %tnt = load <4 x float>, ptr addrspace(2) @fc_tint.MTL_FC_INIT_6_v4, align 16
  %enb = icmp ne i8 %en, 0
  %enfs = uitofp i1 %enb to float
  %cntf = sitofp i32 %cnt to float
  %mskf = uitofp i32 %msk to float
  %gnf = fpext half %gn to float
  %u0 = fmul fast float %u, %scl
  %u1 = fadd fast float %u0, %cntf
  %u2 = fadd fast float %u1, %mskf
  %u3 = fadd fast float %u2, %gnf
  %u4 = fadd fast float %u3, %enfs
  %v0 = fadd fast float %v, %u4
  %off0 = extractelement <2 x float> %off, i64 0
  %off1 = extractelement <2 x float> %off, i64 1
  %r0 = fadd fast float %u4, %off0
  %r1 = fadd fast float %v0, %off1
  %q0 = insertelement <4 x float> undef, float %r0, i64 0
  %q1 = insertelement <4 x float> %q0, float %r1, i64 1
  %q2 = insertelement <4 x float> %q1, float %u4, i64 2
  %q3 = insertelement <4 x float> %q2, float 1.000000e+00, i64 3
  %res = fadd fast <4 x float> %q3, %tnt
  ret <4 x float> %res
}

!air.fragment = !{!0}
!0 = !{ptr @phase18_gfx_ps_fc_types, !1, !2}
!1 = !{!3}
!2 = !{!4}
!3 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4", !"air.arg_name", !"color"}
!4 = !{i32 0, !"air.fragment_input", !"air.center", !"air.perspective", !"air.arg_type_name", !"float2", !"air.arg_name", !"uv"}
!5 = !{ptr addrspace(2) @fc_enable.MTL_FC_INIT_0_b, !"bool", !"enable", i32 0, i1 true}
!6 = !{ptr addrspace(2) @fc_count.MTL_FC_INIT_1_i, !"int", !"count", i32 1, i1 true}
!7 = !{ptr addrspace(2) @fc_mask.MTL_FC_INIT_2_u, !"uint", !"mask", i32 2, i1 true}
!8 = !{ptr addrspace(2) @fc_scale.MTL_FC_INIT_3_f, !"float", !"scale", i32 3, i1 true}
!9 = !{ptr addrspace(2) @fc_gain.MTL_FC_INIT_4_h, !"half", !"gain", i32 4, i1 true}
!10 = !{ptr addrspace(2) @fc_offset.MTL_FC_INIT_5_v2, !"float2", !"offset", i32 5, i1 true}
!11 = !{ptr addrspace(2) @fc_tint.MTL_FC_INIT_6_v4, !"float4", !"tint", i32 6, i1 true}
!air.function_constants = !{!5, !6, !7, !8, !9, !10, !11}
