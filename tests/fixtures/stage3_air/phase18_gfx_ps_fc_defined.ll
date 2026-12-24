; Hand-written synthetic AIR fragment shader: Wave 18B (Item 272) is_function_constant_defined matrix (PS).
; Declares one required bool function constant (index 0) and one optional float function constant (index 1),
; and queries air.is_function_constant_defined() on both. The defined predicate selects distinct output
; colors (defined=true vs defined=false) so optional-unspecialized (defined=false) and explicit-zero
; (defined=true) produce distinct ISA, while a required unspecialized constant fails closed on the query.
;
; SPDX-License-Identifier: MIT

target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f16:16:16-f32:32:32"
target triple = "air64-apple-macosx15.0.0"

@fc_req.MTL_FC_INIT_0_b = internal addrspace(2) externally_initialized constant i8 undef, section "air.fc_initializer", align 1
@fc_opt.MTL_FC_INIT_1_f = internal addrspace(2) externally_initialized constant float undef, section "air.fc_initializer", align 4

declare i1 @air.is_function_constant_defined(ptr addrspace(2) captures(none))

define <4 x float> @phase18_gfx_ps_fc_defined(<2 x float> %uv) {
entry:
  %is_req = call i1 @air.is_function_constant_defined(ptr addrspace(2) captures(none) @fc_req.MTL_FC_INIT_0_b)
  %is_opt = call i1 @air.is_function_constant_defined(ptr addrspace(2) captures(none) @fc_opt.MTL_FC_INIT_1_f)
  %rv = load i8, ptr addrspace(2) @fc_req.MTL_FC_INIT_0_b, align 1
  %rc = icmp ne i8 %rv, 0
  %ov = load float, ptr addrspace(2) @fc_opt.MTL_FC_INIT_1_f, align 4
  %defined_color = select i1 %is_opt, <4 x float> <float 7.500000e-01, float 5.000000e-01, float 2.500000e-01, float 1.000000e+00>, <4 x float> <float 2.500000e-01, float 5.000000e-01, float 7.500000e-01, float 1.000000e+00>
  %req_color = select i1 %is_req, <4 x float> %defined_color, <4 x float> zeroinitializer
  %req_color2 = select i1 %rc, <4 x float> %req_color, <4 x float> <float 1.000000e+00, float 0.000000e+00, float 0.000000e+00, float 1.000000e+00>
  %s0 = insertelement <4 x float> undef, float %ov, i64 0
  %s1 = insertelement <4 x float> %s0, float %ov, i64 1
  %s2 = insertelement <4 x float> %s1, float %ov, i64 2
  %s3 = insertelement <4 x float> %s2, float %ov, i64 3
  %res = fadd fast <4 x float> %req_color2, %s3
  ret <4 x float> %res
}

!air.fragment = !{!0}
!0 = !{ptr @phase18_gfx_ps_fc_defined, !1, !2}
!1 = !{!3}
!2 = !{!4}
!3 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4", !"air.arg_name", !"color"}
!4 = !{i32 0, !"air.fragment_input", !"air.center", !"air.perspective", !"air.arg_type_name", !"float2", !"air.arg_name", !"uv"}
!5 = !{ptr addrspace(2) @fc_req.MTL_FC_INIT_0_b, !"bool", !"req", i32 0, i1 true}
!6 = !{ptr addrspace(2) @fc_opt.MTL_FC_INIT_1_f, !"float", !"opt", i32 1, i1 false}
!air.function_constants = !{!5, !6}
