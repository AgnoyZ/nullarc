; Hand-authored interpolated VS exporting position, color and UV.
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f16:16:16-f32:32:32"
target triple = "air64-apple-macosx15.0.0"
%struct.vertex = type { <4 x float>, <4 x float>, <2 x float> }
define <{ <4 x float>, <4 x float>, <2 x float> }> @p2c_interp_vs(ptr addrspace(1) readonly align 16 %vb, i32 %vid) {
entry:
  %v = getelementptr inbounds %struct.vertex, ptr addrspace(1) %vb, i32 %vid
  %posp = getelementptr inbounds %struct.vertex, ptr addrspace(1) %vb, i32 %vid, i32 0
  %pos = load <4 x float>, ptr addrspace(1) %posp, align 16
  %colp = getelementptr inbounds %struct.vertex, ptr addrspace(1) %vb, i32 %vid, i32 1
  %color = load <4 x float>, ptr addrspace(1) %colp, align 16
  %uvp = getelementptr inbounds %struct.vertex, ptr addrspace(1) %vb, i32 %vid, i32 2
  %uv = load <2 x float>, ptr addrspace(1) %uvp, align 8
  %local = alloca [2 x <2 x float>], align 8
  %slot = getelementptr inbounds [2 x <2 x float>], ptr %local, i32 0, i32 1
  store <2 x float> %uv, ptr %slot, align 8
  %uvcopy = load <2 x float>, ptr %slot, align 8
  %r0 = insertvalue <{ <4 x float>, <4 x float>, <2 x float> }> undef, <4 x float> %pos, 0
  %r1 = insertvalue <{ <4 x float>, <4 x float>, <2 x float> }> %r0, <4 x float> %color, 1
  %r2 = insertvalue <{ <4 x float>, <4 x float>, <2 x float> }> %r1, <2 x float> %uvcopy, 2
  ret <{ <4 x float>, <4 x float>, <2 x float> }> %r2
}
!air.vertex = !{!0}
!0 = !{ptr @p2c_interp_vs, !1, !2}
!1 = !{!3, !4, !5}
!2 = !{!6, !7}
!3 = !{!"air.position", !"air.arg_type_name", !"float4", !"air.arg_name", !"position"}
!4 = !{!"air.vertex_output", !"air.arg_type_name", !"float4", !"air.arg_name", !"color"}
!5 = !{!"air.vertex_output", !"air.arg_type_name", !"float2", !"air.arg_name", !"uv"}
!6 = !{i32 0, !"air.buffer", !"air.address_space", i32 1, !"air.arg_type_size", i32 40, !"air.arg_type_name", !"vertex", !"air.arg_name", !"vb"}
!7 = !{i32 1, !"air.vertex_id", !"air.arg_type_name", !"uint", !"air.arg_name", !"vid"}
