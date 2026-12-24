; Hand-written synthetic AIR fragment shader: Wave 18B (Item 272) unsupported matrix function constant (PS).
; Matrix function constants are not modeled by the runtime FC ABI; the loader must refuse fail-closed.
;
; SPDX-License-Identifier: MIT

target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f16:16:16-f32:32:32"
target triple = "air64-apple-macosx15.0.0"

@fc_mat.MTL_FC_INIT_0_m = internal addrspace(2) externally_initialized constant [4 x float] undef, section "air.fc_initializer", align 16

define <4 x float> @phase18_fc_unsupported_matrix(<2 x float> %uv) {
entry:
  ret <4 x float> <float 2.500000e-01, float 5.000000e-01, float 7.500000e-01, float 1.000000e+00>
}

!air.fragment = !{!0}
!0 = !{ptr @phase18_fc_unsupported_matrix, !1, !2}
!1 = !{!3}
!2 = !{!4}
!3 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4", !"air.arg_name", !"color"}
!4 = !{i32 0, !"air.fragment_input", !"air.center", !"air.perspective", !"air.arg_type_name", !"float2", !"air.arg_name", !"uv"}
!5 = !{ptr addrspace(2) @fc_mat.MTL_FC_INIT_0_m, !"float2x2", !"mat", i32 0, i1 true}
!air.function_constants = !{!5}
