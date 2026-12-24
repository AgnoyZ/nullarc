; SPDX-License-Identifier: MIT
; Wave 17B (Item 269) synthetic AIR vertex shader: buffer(0) + air.vertex_id, exports [[position]],
; air.point_size (PSIZE) and one float4 varying. The unchanged compiler must set
; PA_CL_VS_OUT_CNTL.USE_VTX_POINT_SIZE for this shader (drives PA_SU point-sprite extent).
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f16:16:16-f32:32:32"
target triple = "air64-apple-macosx15.0.0"

define <{ <4 x float>, float, <4 x float> }> @wave17b_gfx_vs_point_size(ptr addrspace(2) readonly align 16 %u, i32 %vid) {
entry:
  %p0 = load <4 x float>, ptr addrspace(2) %u, align 16
  %vif = uitofp i32 %vid to float
  %c0 = insertelement <4 x float> undef, float %vif, i64 0
  %c1 = insertelement <4 x float> %c0, float 5.000000e-01, i64 1
  %c2 = insertelement <4 x float> %c1, float 7.500000e-01, i64 2
  %c3 = insertelement <4 x float> %c2, float 1.000000e+00, i64 3
  %r0 = insertvalue <{ <4 x float>, float, <4 x float> }> undef, <4 x float> %p0, 0
  %r1 = insertvalue <{ <4 x float>, float, <4 x float> }> %r0, float 1.600000e+01, 1
  %r2 = insertvalue <{ <4 x float>, float, <4 x float> }> %r1, <4 x float> %c3, 2
  ret <{ <4 x float>, float, <4 x float> }> %r2
}

!air.vertex = !{!0}
!0 = !{ptr @wave17b_gfx_vs_point_size, !1, !2}
!1 = !{!3, !4, !5}
!2 = !{!6, !7}
!3 = !{!"air.position", !"air.arg_type_name", !"float4", !"air.arg_name", !"position"}
!4 = !{!"air.point_size", !"air.arg_type_name", !"float", !"air.arg_name", !"psize"}
!5 = !{!"air.vertex_output", !"air.arg_type_name", !"float4", !"air.arg_name", !"c0"}
!6 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", 16, !"air.arg_type_name", !"float4", !"air.arg_name", !"u"}
!7 = !{i32 1, !"air.vertex_id", !"air.arg_type_name", !"uint", !"air.arg_name", !"vid"}
