; SPDX-License-Identifier: MIT
; Wave 14 W14-NM1 synthetic AIR vertex shader for the native G2 4x MSAA resolve pass.
; Fullscreen triangle from [[vertex_id]] exporting [[position]] and normalized [[stage_in]] UV
; through the GFX11 NGG-VS attribute ring (no vertex buffer needed).
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f16:16:16-f32:32:32"
target triple = "air64-apple-macosx15.0.0"

define <{ <4 x float>, <2 x float> }> @g2_resolve_vs(i32 %vid) {
entry:
  %is1 = icmp eq i32 %vid, 1
  %is2 = icmp eq i32 %vid, 2
  %px = select i1 %is1, float 3.000000e+00, float -1.000000e+00
  %py = select i1 %is2, float 3.000000e+00, float -1.000000e+00
  %p0 = insertelement <4 x float> undef, float %px, i64 0
  %p1 = insertelement <4 x float> %p0, float %py, i64 1
  %p2 = insertelement <4 x float> %p1, float 0.000000e+00, i64 2
  %pos = insertelement <4 x float> %p2, float 1.000000e+00, i64 3
  %hx = fmul float %px, 5.000000e-01
  %ux = fadd float %hx, 5.000000e-01
  %hy = fmul float %py, 5.000000e-01
  %uy = fadd float %hy, 5.000000e-01
  %u0 = insertelement <2 x float> undef, float %ux, i64 0
  %uv = insertelement <2 x float> %u0, float %uy, i64 1
  %r0 = insertvalue <{ <4 x float>, <2 x float> }> undef, <4 x float> %pos, 0
  %r1 = insertvalue <{ <4 x float>, <2 x float> }> %r0, <2 x float> %uv, 1
  ret <{ <4 x float>, <2 x float> }> %r1
}

!air.vertex = !{!0}
!0 = !{ptr @g2_resolve_vs, !1, !2}
!1 = !{!3, !4}
!2 = !{!5}
!3 = !{!"air.position", !"air.arg_type_name", !"float4", !"air.arg_name", !"position"}
!4 = !{!"air.vertex_output", !"air.arg_type_name", !"float2", !"air.arg_name", !"uv"}
!5 = !{i32 0, !"air.vertex_id", !"air.arg_type_name", !"uint", !"air.arg_name", !"vid"}
