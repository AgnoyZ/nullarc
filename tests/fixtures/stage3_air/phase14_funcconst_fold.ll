; Hand-written synthetic AIR compute kernel: Phase 14 function constants specialization and folding.
; Declares one required bool function constant (func_scale) and one optional float function constant
; (func_bias). The body queries air.is_function_constant_defined for both, loads both constants, and
; blends them with a buffer value. Required constants must be specialized via NULLARC_AIR_FC_SPEC (or
; --fc-spec=); optional unspecialized constants materialize as zero/false per Metal section 5.8.
;
; SPDX-License-Identifier: MIT

target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f16:16:16-f32:32:32"
target triple = "air64-apple-macosx15.0.0"

@fc_scale.MTL_FC_INIT_0_b = internal addrspace(2) externally_initialized constant i8 undef, section "air.fc_initializer", align 1
@fc_bias.MTL_FC_INIT_1_f = internal addrspace(2) externally_initialized constant float undef, section "air.fc_initializer", align 4

declare i1 @air.is_function_constant_defined(ptr addrspace(2) captures(none))
declare float @air.normalize_function_constant_predicate.f32(float)

define void @phase14_funcconst_fold(ptr addrspace(1) %in, ptr addrspace(1) %out, i32 %tid) {
entry:
  %is_scale = call i1 @air.is_function_constant_defined(ptr addrspace(2) captures(none) @fc_scale.MTL_FC_INIT_0_b)
  %is_bias = call i1 @air.is_function_constant_defined(ptr addrspace(2) captures(none) @fc_bias.MTL_FC_INIT_1_f)
  %sv = load i8, ptr addrspace(2) @fc_scale.MTL_FC_INIT_0_b, align 1
  %scale_i = zext i8 %sv to i32
  %scale = sitofp i32 %scale_i to float
  %scale_norm = call float @air.normalize_function_constant_predicate.f32(float %scale)
  %bv = load float, ptr addrspace(2) @fc_bias.MTL_FC_INIT_1_f, align 4
  %idx = zext i32 %tid to i64
  %ip = getelementptr inbounds float, ptr addrspace(1) %in, i64 %idx
  %x = load float, ptr addrspace(1) %ip, align 4
  %y0 = fmul fast float %x, %scale_norm
  %y1 = fadd fast float %y0, %bv
  %sel0 = select i1 %is_scale, float %y1, float 0.000000e+00
  %sel1 = select i1 %is_bias, float %sel0, float %y0
  %op = getelementptr inbounds float, ptr addrspace(1) %out, i64 %idx
  store float %sel1, ptr addrspace(1) %op, align 4
  ret void
}

!air.kernel = !{!0}
!0 = !{ptr @phase14_funcconst_fold, !1, !2}
!1 = !{}
!2 = !{!3, !4, !5}
!3 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"float", !"air.arg_name", !"in"}
!4 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"float", !"air.arg_name", !"out"}
!5 = !{i32 2, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"tid"}
!6 = !{ptr addrspace(2) @fc_scale.MTL_FC_INIT_0_b, !"bool", !"func_scale", i32 0, i1 true}
!7 = !{ptr addrspace(2) @fc_bias.MTL_FC_INIT_1_f, !"float", !"func_bias", i32 1, i1 false}
!air.function_constants = !{!6, !7}
