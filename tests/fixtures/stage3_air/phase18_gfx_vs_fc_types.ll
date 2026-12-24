; Hand-written synthetic AIR vertex shader: Wave 18B (Item 272) Function Constant scalar/vector type matrix (VS).
; Declares seven required function constants covering every supported scalar/vector FC family:
;   index 0 bool, index 1 int32, index 2 uint32, index 3 float, index 4 half, index 5 float2, index 6 float4.
; All seven must be specialized; the body folds every value into the exported clip-space position so each
; constant produces an observable ISA difference.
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

define <4 x float> @phase18_gfx_vs_fc_types(i32 %vid) {
entry:
  %vf = uitofp i32 %vid to float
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
  %x0 = fmul fast float %vf, %scl
  %x1 = fadd fast float %x0, %cntf
  %x2 = fadd fast float %x1, %mskf
  %x3 = fadd fast float %x2, %gnf
  %x4 = fadd fast float %x3, %enfs
  %off0 = extractelement <2 x float> %off, i64 0
  %off1 = extractelement <2 x float> %off, i64 1
  %p0 = insertelement <4 x float> undef, float %x4, i64 0
  %p1 = insertelement <4 x float> %p0, float %off0, i64 1
  %p2 = insertelement <4 x float> %p1, float %off1, i64 2
  %p3 = insertelement <4 x float> %p2, float 1.000000e+00, i64 3
  %res = fadd fast <4 x float> %p3, %tnt
  ret <4 x float> %res
}

!air.vertex = !{!0}
!0 = !{ptr @phase18_gfx_vs_fc_types, !1, !2}
!1 = !{!3}
!2 = !{!4}
!3 = !{!"air.position", !"air.arg_type_name", !"float4", !"air.arg_name", !"position"}
!4 = !{i32 0, !"air.vertex_id", !"air.arg_type_name", !"uint", !"air.arg_name", !"vid"}
!5 = !{ptr addrspace(2) @fc_enable.MTL_FC_INIT_0_b, !"bool", !"enable", i32 0, i1 true}
!6 = !{ptr addrspace(2) @fc_count.MTL_FC_INIT_1_i, !"int", !"count", i32 1, i1 true}
!7 = !{ptr addrspace(2) @fc_mask.MTL_FC_INIT_2_u, !"uint", !"mask", i32 2, i1 true}
!8 = !{ptr addrspace(2) @fc_scale.MTL_FC_INIT_3_f, !"float", !"scale", i32 3, i1 true}
!9 = !{ptr addrspace(2) @fc_gain.MTL_FC_INIT_4_h, !"half", !"gain", i32 4, i1 true}
!10 = !{ptr addrspace(2) @fc_offset.MTL_FC_INIT_5_v2, !"float2", !"offset", i32 5, i1 true}
!11 = !{ptr addrspace(2) @fc_tint.MTL_FC_INIT_6_v4, !"float4", !"tint", i32 6, i1 true}
!air.function_constants = !{!5, !6, !7, !8, !9, !10, !11}
