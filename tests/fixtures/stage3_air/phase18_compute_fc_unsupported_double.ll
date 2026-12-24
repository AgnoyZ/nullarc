; Hand-written synthetic AIR compute kernel: Wave 18B (Item 272) unsupported double function constant (CS).
; Exercises the compute-stage loader guard for unsupported double FC metadata.
;
; SPDX-License-Identifier: MIT

target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f16:16:16-f32:32:32"
target triple = "air64-apple-macosx15.0.0"

@fc_d.MTL_FC_INIT_0_d = internal addrspace(2) externally_initialized constant double undef, section "air.fc_initializer", align 8

define void @phase18_compute_fc_unsupported_double(ptr addrspace(1) %in, ptr addrspace(1) %out, i32 %tid) {
entry:
  %idx = zext i32 %tid to i64
  %ip = getelementptr inbounds float, ptr addrspace(1) %in, i64 %idx
  %x = load float, ptr addrspace(1) %ip, align 4
  %d = load double, ptr addrspace(2) @fc_d.MTL_FC_INIT_0_d, align 8
  %f = fptrunc double %d to float
  %y = fadd fast float %x, %f
  %op = getelementptr inbounds float, ptr addrspace(1) %out, i64 %idx
  store float %y, ptr addrspace(1) %op, align 4
  ret void
}

!air.kernel = !{!0}
!0 = !{ptr @phase18_compute_fc_unsupported_double, !1, !2}
!1 = !{}
!2 = !{!3, !4, !5}
!3 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"float", !"air.arg_name", !"in"}
!4 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"float", !"air.arg_name", !"out"}
!5 = !{i32 2, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"tid"}
!6 = !{ptr addrspace(2) @fc_d.MTL_FC_INIT_0_d, !"double", !"gain", i32 0, i1 true}
!air.function_constants = !{!6}
