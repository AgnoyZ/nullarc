; Hand-written synthetic AIR compute kernel: Wave 18B (Item 272) compute-stage Function Constant type matrix.
; Declares seven required function constants (bool, int32, uint32, float, half, float2, float4) and folds
; all of them into the output element alongside the input buffer value, exercising the compute FC compile path.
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

define void @phase18_compute_fc_types(ptr addrspace(1) %in, ptr addrspace(1) %out, i32 %tid) {
entry:
  %idx = zext i32 %tid to i64
  %ip = getelementptr inbounds float, ptr addrspace(1) %in, i64 %idx
  %x = load float, ptr addrspace(1) %ip, align 4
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
  %off0 = extractelement <2 x float> %off, i64 0
  %off1 = extractelement <2 x float> %off, i64 1
  %t0 = extractelement <4 x float> %tnt, i64 0
  %t1 = extractelement <4 x float> %tnt, i64 1
  %t2 = extractelement <4 x float> %tnt, i64 2
  %t3 = extractelement <4 x float> %tnt, i64 3
  %y0 = fmul fast float %x, %scl
  %y1 = fadd fast float %y0, %cntf
  %y2 = fadd fast float %y1, %mskf
  %y3 = fadd fast float %y2, %gnf
  %y4 = fadd fast float %y3, %enfs
  %y5 = fadd fast float %y4, %off0
  %y6 = fadd fast float %y5, %off1
  %y7 = fadd fast float %y6, %t0
  %y8 = fadd fast float %y7, %t1
  %y9 = fadd fast float %y8, %t2
  %y10 = fadd fast float %y9, %t3
  %op = getelementptr inbounds float, ptr addrspace(1) %out, i64 %idx
  store float %y10, ptr addrspace(1) %op, align 4
  ret void
}

!air.kernel = !{!0}
!0 = !{ptr @phase18_compute_fc_types, !1, !2}
!1 = !{}
!2 = !{!3, !4, !5}
!3 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"float", !"air.arg_name", !"in"}
!4 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"float", !"air.arg_name", !"out"}
!5 = !{i32 2, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"tid"}
!6 = !{ptr addrspace(2) @fc_enable.MTL_FC_INIT_0_b, !"bool", !"enable", i32 0, i1 true}
!7 = !{ptr addrspace(2) @fc_count.MTL_FC_INIT_1_i, !"int", !"count", i32 1, i1 true}
!8 = !{ptr addrspace(2) @fc_mask.MTL_FC_INIT_2_u, !"uint", !"mask", i32 2, i1 true}
!9 = !{ptr addrspace(2) @fc_scale.MTL_FC_INIT_3_f, !"float", !"scale", i32 3, i1 true}
!10 = !{ptr addrspace(2) @fc_gain.MTL_FC_INIT_4_h, !"half", !"gain", i32 4, i1 true}
!11 = !{ptr addrspace(2) @fc_offset.MTL_FC_INIT_5_v2, !"float2", !"offset", i32 5, i1 true}
!12 = !{ptr addrspace(2) @fc_tint.MTL_FC_INIT_6_v4, !"float4", !"tint", i32 6, i1 true}
!air.function_constants = !{!6, !7, !8, !9, !10, !11, !12}
