; Hand-written synthetic AIR fragment shader: Wave 18B (Item 272) unsupported double function constant (PS).
; Metal's MTLDataType has no double FC and the runtime FC ABI has no double type, so the loader must refuse
; this module fail-closed with a deterministic diagnostic instead of mis-encoding or truncating the value.
;
; SPDX-License-Identifier: MIT

target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f16:16:16-f32:32:32"
target triple = "air64-apple-macosx15.0.0"

@fc_d.MTL_FC_INIT_0_d = internal addrspace(2) externally_initialized constant double undef, section "air.fc_initializer", align 8

define <4 x float> @phase18_fc_unsupported_double(<2 x float> %uv) {
entry:
  %d = load double, ptr addrspace(2) @fc_d.MTL_FC_INIT_0_d, align 8
  %f = fptrunc double %d to float
  %q0 = insertelement <4 x float> undef, float %f, i64 0
  %q1 = insertelement <4 x float> %q0, float %f, i64 1
  %q2 = insertelement <4 x float> %q1, float %f, i64 2
  %q3 = insertelement <4 x float> %q2, float 1.000000e+00, i64 3
  ret <4 x float> %q3
}

!air.fragment = !{!0}
!0 = !{ptr @phase18_fc_unsupported_double, !1, !2}
!1 = !{!3}
!2 = !{!4}
!3 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4", !"air.arg_name", !"color"}
!4 = !{i32 0, !"air.fragment_input", !"air.center", !"air.perspective", !"air.arg_type_name", !"float2", !"air.arg_name", !"uv"}
!5 = !{ptr addrspace(2) @fc_d.MTL_FC_INIT_0_d, !"double", !"gain", i32 0, i1 true}
!air.function_constants = !{!5}
