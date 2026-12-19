; Hand-written synthetic AIR vertex shader: Phase 12 [[stage_in]] vertex input table lowering.
; Consumes two stage-in attributes (location 0 float3 position, location 1 float2 UV) plus
; vertex_id, exports clip-space [[position]] and an interpolated UV varying via GFX11 NGG-VS.
;
; SPDX-License-Identifier: MIT

target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f16:16:16-f32:32:32"
target triple = "air64-apple-macosx15.0.0"

define <{ <4 x float>, <2 x float> }> @phase12_gfx_vs_vertex_input(<3 x float> %pos, <2 x float> %uv, i32 %vid) {
entry:
  %px = extractelement <3 x float> %pos, i64 0
  %py = extractelement <3 x float> %pos, i64 1
  %pz = extractelement <3 x float> %pos, i64 2
  %p0 = insertelement <4 x float> undef, float %px, i64 0
  %p1 = insertelement <4 x float> %p0, float %py, i64 1
  %p2 = insertelement <4 x float> %p1, float %pz, i64 2
  %p3 = insertelement <4 x float> %p2, float 1.000000e+00, i64 3

  %vidf = uitofp i32 %vid to float
  %bias = fmul fast float %vidf, 1.000000e-04

  %u0 = extractelement <2 x float> %uv, i64 0
  %v0 = extractelement <2 x float> %uv, i64 1
  %u = fadd fast float %u0, %bias
  %uv0 = insertelement <2 x float> undef, float %u, i64 0
  %uv1 = insertelement <2 x float> %uv0, float %v0, i64 1

  %r0 = insertvalue <{ <4 x float>, <2 x float> }> undef, <4 x float> %p3, 0
  %r1 = insertvalue <{ <4 x float>, <2 x float> }> %r0, <2 x float> %uv1, 1
  ret <{ <4 x float>, <2 x float> }> %r1
}

!air.vertex = !{!0}
!0 = !{ptr @phase12_gfx_vs_vertex_input, !1, !2}
!1 = !{!3, !4}
!2 = !{!5, !6, !7}
!3 = !{!"air.position", !"air.arg_type_name", !"float4", !"air.arg_name", !"position"}
!4 = !{!"air.vertex_output", !"air.arg_type_name", !"float2", !"air.arg_name", !"uv"}
!5 = !{i32 0, !"air.vertex_input", !"air.location_index", i32 0, i32 1, !"air.arg_type_name", !"float3", !"air.arg_name", !"pos"}
!6 = !{i32 1, !"air.vertex_input", !"air.location_index", i32 1, i32 1, !"air.arg_type_name", !"float2", !"air.arg_name", !"uv"}
!7 = !{i32 2, !"air.vertex_id", !"air.arg_type_name", !"uint", !"air.arg_name", !"vid"}
