; Hand-written synthetic AIR vertex shader: Phase 18 air.base_instance lowering (VS).
; Uses a uniform buffer, air.vertex_id and air.base_instance, exports position plus one varying so the
; VS USER_DATA layout is buffers(2) + attr ring(4) + {base_vertex, base_instance}(2) = 8 SGPRs.
;
; SPDX-License-Identifier: MIT

target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f16:16:16-f32:32:32"
target triple = "air64-apple-macosx15.0.0"

define <{ <4 x float>, <2 x float> }> @phase18_gfx_vs_base_instance(ptr addrspace(2) readonly align 16 %u, i32 %vid, i32 %bi) {
entry:
  %rect = load <4 x float>, ptr addrspace(2) %u, align 16
  %x0 = extractelement <4 x float> %rect, i64 0
  %y0 = extractelement <4 x float> %rect, i64 1
  %vif = uitofp i32 %vid to float
  %bif = uitofp i32 %bi to float
  %step = fmul fast float %vif, 1.000000e-02
  %off = fmul fast float %bif, 1.000000e-03
  %px = fadd fast float %x0, %step
  %py = fadd fast float %y0, %off
  %p0 = insertelement <4 x float> undef, float %px, i64 0
  %p1 = insertelement <4 x float> %p0, float %py, i64 1
  %p2 = insertelement <4 x float> %p1, float 0.000000e+00, i64 2
  %p3 = insertelement <4 x float> %p2, float 1.000000e+00, i64 3
  %uv0 = insertelement <2 x float> undef, float %off, i64 0
  %uv1 = insertelement <2 x float> %uv0, float %step, i64 1
  %r0 = insertvalue <{ <4 x float>, <2 x float> }> undef, <4 x float> %p3, 0
  %r1 = insertvalue <{ <4 x float>, <2 x float> }> %r0, <2 x float> %uv1, 1
  ret <{ <4 x float>, <2 x float> }> %r1
}

!air.vertex = !{!0}
!0 = !{ptr @phase18_gfx_vs_base_instance, !1, !2}
!1 = !{!3, !4}
!2 = !{!5, !6, !7}
!3 = !{!"air.position", !"air.arg_type_name", !"float4", !"air.arg_name", !"position"}
!4 = !{!"air.vertex_output", !"air.arg_type_name", !"float2", !"air.arg_name", !"uv"}
!5 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 16, !"air.arg_type_name", !"float4", !"air.arg_name", !"u"}
!6 = !{i32 1, !"air.vertex_id", !"air.arg_type_name", !"uint", !"air.arg_name", !"vid"}
!7 = !{i32 2, !"air.base_instance", !"air.arg_type_name", !"uint", !"air.arg_name", !"bi"}
