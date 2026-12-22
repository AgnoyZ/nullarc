; SPDX-License-Identifier: MIT
; W10-NM3 synthetic AIR vertex shader: VBO + UBO (two 64-bit buffer BDAs) plus an inline uint scalar,
; exporting [[position]] and one vertex-color varying through the GFX11 NGG-VS attribute ring.
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f16:16:16-f32:32:32"
target triple = "air64-apple-macosx15.0.0"

%struct.vtx3d = type { <4 x float>, <4 x float> }

define <{ <4 x float>, <4 x float> }> @gfx_vs_multibuf_scalar(ptr addrspace(1) readonly align 16 %vb, ptr addrspace(1) readonly align 16 %ubo, i32 %count, i32 %vid) {
entry:
  %wrapped = urem i32 %vid, %count
  %vtx = getelementptr inbounds %struct.vtx3d, ptr addrspace(1) %vb, i32 %wrapped
  %pos = load <4 x float>, ptr addrspace(1) %vtx, align 16
  %col_ptr = getelementptr inbounds %struct.vtx3d, ptr addrspace(1) %vtx, i32 1
  %color = load <4 x float>, ptr addrspace(1) %col_ptr, align 16
  %tint = load <4 x float>, ptr addrspace(1) %ubo, align 16
  %outc = fmul fast <4 x float> %color, %tint
  %r0 = insertvalue <{ <4 x float>, <4 x float> }> undef, <4 x float> %pos, 0
  %r1 = insertvalue <{ <4 x float>, <4 x float> }> %r0, <4 x float> %outc, 1
  ret <{ <4 x float>, <4 x float> }> %r1
}

!air.vertex = !{!0}
!0 = !{ptr @gfx_vs_multibuf_scalar, !1, !2}
!1 = !{!3, !4}
!2 = !{!5, !6, !7, !8}
!3 = !{!"air.position", !"air.arg_type_name", !"float4", !"air.arg_name", !"position"}
!4 = !{!"air.vertex_output", !"air.arg_type_name", !"float4", !"air.arg_name", !"color"}
!5 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 32, !"air.arg_type_name", !"vtx3d", !"air.arg_name", !"vb"}
!6 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 16, !"air.arg_type_name", !"float4", !"air.arg_name", !"ubo"}
!7 = !{i32 2, !"air.arg_type_name", !"uint", !"air.arg_name", !"count"}
!8 = !{i32 3, !"air.vertex_id", !"air.arg_type_name", !"uint", !"air.arg_name", !"vid"}
