; Hand-written synthetic AIR vertex shader: 3D per-vertex VBO load + color varying (gfx_vs_3d_vbo_color).
; Reads clip-space (x, y, z, w) position and vertex color from a 64-bit BDA vertex buffer (ptr addrspace(1)
; via USER_DATA_GS[0:1]) indexed by hardware vertex_id, exports [[position]] and attr0 vertex color via GFX11 NGG-VS.
;
; SPDX-License-Identifier: MIT

target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f16:16:16-f32:32:32"
target triple = "air64-apple-macosx15.0.0"

%struct.vtx3d = type { <4 x float>, <4 x float> }

define <{ <4 x float>, <4 x float> }> @gfx_vs_3d_vbo_color(ptr addrspace(1) readonly align 16 %vb, i32 %vid) {
entry:
  %vtx = getelementptr inbounds %struct.vtx3d, ptr addrspace(1) %vb, i32 %vid
  %pos = load <4 x float>, ptr addrspace(1) %vtx, align 16
  %col_ptr = getelementptr inbounds %struct.vtx3d, ptr addrspace(1) %vb, i32 %vid, i32 1
  %color = load <4 x float>, ptr addrspace(1) %col_ptr, align 16

  %r0 = insertvalue <{ <4 x float>, <4 x float> }> undef, <4 x float> %pos, 0
  %r1 = insertvalue <{ <4 x float>, <4 x float> }> %r0, <4 x float> %color, 1
  ret <{ <4 x float>, <4 x float> }> %r1
}

!air.vertex = !{!0}
!0 = !{ptr @gfx_vs_3d_vbo_color, !1, !2}
!1 = !{!3, !4}
!2 = !{!5, !6}
!3 = !{!"air.position", !"air.arg_type_name", !"float4", !"air.arg_name", !"position"}
!4 = !{!"air.vertex_output", !"air.arg_type_name", !"float4", !"air.arg_name", !"color"}
!5 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 32, !"air.arg_type_name", !"vtx3d", !"air.arg_name", !"vb"}
!6 = !{i32 1, !"air.vertex_id", !"air.arg_type_name", !"uint", !"air.arg_name", !"vid"}
