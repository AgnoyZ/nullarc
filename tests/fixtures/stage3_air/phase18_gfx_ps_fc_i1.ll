; Hand-written synthetic AIR fragment shader: Phase 18 / Wave 18A-2 bool function constant loaded as i1.
; A direct `load i1` from the required MTL_FC_INIT global must fold to a boolean immediate and specialize to
; distinct ISA per value; omitting the specialization must fail closed (never emit a 1-bit memory load).
;
; SPDX-License-Identifier: MIT

target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f16:16:16-f32:32:32"
target triple = "air64-apple-macosx15.0.0"

@fc_use_alt.MTL_FC_INIT_0_b = internal addrspace(2) externally_initialized constant i1 undef, section "air.fc_initializer", align 1

define <4 x float> @phase18_gfx_ps_fc_i1(<2 x float> %uv) {
entry:
  %v = load i1, ptr addrspace(2) @fc_use_alt.MTL_FC_INIT_0_b, align 1
  %r = select i1 %v, <4 x float> <float 2.500000e-01, float 5.000000e-01, float 7.500000e-01, float 1.000000e+00>, <4 x float> <float 7.500000e-01, float 5.000000e-01, float 2.500000e-01, float 1.000000e+00>
  ret <4 x float> %r
}

!air.fragment = !{!0}
!0 = !{ptr @phase18_gfx_ps_fc_i1, !1, !2}
!1 = !{!3}
!2 = !{!4}
!3 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4", !"air.arg_name", !"color"}
!4 = !{i32 0, !"air.fragment_input", !"air.center", !"air.perspective", !"air.arg_type_name", !"float2", !"air.arg_name", !"uv"}
!5 = !{ptr addrspace(2) @fc_use_alt.MTL_FC_INIT_0_b, !"bool", !"use_alt", i32 0, i1 true}
!air.function_constants = !{!5}
