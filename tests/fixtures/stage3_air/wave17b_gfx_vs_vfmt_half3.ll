; SPDX-License-Identifier: MIT
; Wave 17B (Item 269) synthetic AIR vertex shader: [[stage_in]] half4 attribute at location 0
; (fed by a 3-component MTLVertexFormatHalf3 record -> missing W must read 1.0) plus float4 position
; at location 1, exporting [[position]] and one interpolated float4 varying.
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f16:16:16-f32:32:32"
target triple = "air64-apple-macosx15.0.0"

define <{ <4 x float>, <4 x float> }> @wave17b_gfx_vs_vfmt_half3(<4 x half> %a, <4 x float> %pos) {
entry:
  %x0 = extractelement <4 x half> %a, i64 0
  %x1 = extractelement <4 x half> %a, i64 1
  %x2 = extractelement <4 x half> %a, i64 2
  %x3 = extractelement <4 x half> %a, i64 3
  %f0 = fpext half %x0 to float
  %f1 = fpext half %x1 to float
  %f2 = fpext half %x2 to float
  %f3 = fpext half %x3 to float
  %c0 = insertelement <4 x float> undef, float %f0, i64 0
  %c1 = insertelement <4 x float> %c0, float %f1, i64 1
  %c2 = insertelement <4 x float> %c1, float %f2, i64 2
  %c3 = insertelement <4 x float> %c2, float %f3, i64 3
  %r0 = insertvalue <{ <4 x float>, <4 x float> }> undef, <4 x float> %pos, 0
  %r1 = insertvalue <{ <4 x float>, <4 x float> }> %r0, <4 x float> %c3, 1
  ret <{ <4 x float>, <4 x float> }> %r1
}

!air.vertex = !{!0}
!0 = !{ptr @wave17b_gfx_vs_vfmt_half3, !1, !2}
!1 = !{!3, !4}
!2 = !{!5, !6}
!3 = !{!"air.position", !"air.arg_type_name", !"float4", !"air.arg_name", !"position"}
!4 = !{!"air.vertex_output", !"air.arg_type_name", !"float4", !"air.arg_name", !"c0"}
!5 = !{i32 0, !"air.vertex_input", !"air.location_index", i32 0, i32 1, !"air.arg_type_name", !"half4", !"air.arg_name", !"a"}
!6 = !{i32 1, !"air.vertex_input", !"air.location_index", i32 1, i32 1, !"air.arg_type_name", !"float4", !"air.arg_name", !"pos"}
