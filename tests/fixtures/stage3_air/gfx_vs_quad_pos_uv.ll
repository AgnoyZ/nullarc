; Hand-written synthetic AIR vertex shader: 2D sub-rect quad from vertex_id + uniform rect (gfx_vs_quad_pos_uv).
; Emits clip-space [[position]] (VARYING_SLOT_POS) and interpolated UV varying (VARYING_SLOT_VAR0) via GFX11 NGG-VS.
;
; SPDX-License-Identifier: MIT

target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f16:16:16-f32:32:32"
target triple = "air64-apple-macosx15.0.0"

%struct.quad_uniforms = type { <4 x float>, <4 x float> }

define <{ <4 x float>, <2 x float> }> @gfx_vs_quad_pos_uv(ptr addrspace(2) readonly align 16 %u, i32 %vid) {
entry:
  %pos_rect = load <4 x float>, ptr addrspace(2) %u, align 16
  %uv_ptr = getelementptr inbounds %struct.quad_uniforms, ptr addrspace(2) %u, i64 0, i32 1
  %uv_rect = load <4 x float>, ptr addrspace(2) %uv_ptr, align 16

  %x_shift = lshr i32 26, %vid
  %x_bit = and i32 %x_shift, 1
  %x_sel = icmp ne i32 %x_bit, 0
  %y_shift = lshr i32 52, %vid
  %y_bit = and i32 %y_shift, 1
  %y_sel = icmp ne i32 %y_bit, 0

  %x0 = extractelement <4 x float> %pos_rect, i64 0
  %y0 = extractelement <4 x float> %pos_rect, i64 1
  %x1 = extractelement <4 x float> %pos_rect, i64 2
  %y1 = extractelement <4 x float> %pos_rect, i64 3
  %px = select i1 %x_sel, float %x1, float %x0
  %py = select i1 %y_sel, float %y1, float %y0

  %u0 = extractelement <4 x float> %uv_rect, i64 0
  %v0 = extractelement <4 x float> %uv_rect, i64 1
  %u1 = extractelement <4 x float> %uv_rect, i64 2
  %v1 = extractelement <4 x float> %uv_rect, i64 3
  %tu = select i1 %x_sel, float %u1, float %u0
  %tv = select i1 %y_sel, float %v1, float %v0

  %p0 = insertelement <4 x float> undef, float %px, i64 0
  %p1 = insertelement <4 x float> %p0, float %py, i64 1
  %p2 = insertelement <4 x float> %p1, float 0.000000e+00, i64 2
  %pos = insertelement <4 x float> %p2, float 1.000000e+00, i64 3

  %uv0 = insertelement <2 x float> undef, float %tu, i64 0
  %uv = insertelement <2 x float> %uv0, float %tv, i64 1

  %r0 = insertvalue <{ <4 x float>, <2 x float> }> undef, <4 x float> %pos, 0
  %r1 = insertvalue <{ <4 x float>, <2 x float> }> %r0, <2 x float> %uv, 1
  ret <{ <4 x float>, <2 x float> }> %r1
}

!air.vertex = !{!0}
!0 = !{ptr @gfx_vs_quad_pos_uv, !1, !2}
!1 = !{!3, !4}
!2 = !{!5, !6}
!3 = !{!"air.position", !"air.arg_type_name", !"float4", !"air.arg_name", !"position"}
!4 = !{!"air.vertex_output", !"air.arg_type_name", !"float2", !"air.arg_name", !"uv"}
!5 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 32, !"air.arg_type_name", !"quad_uniforms", !"air.arg_name", !"u"}
!6 = !{i32 1, !"air.vertex_id", !"air.arg_type_name", !"uint", !"air.arg_name", !"vid"}
