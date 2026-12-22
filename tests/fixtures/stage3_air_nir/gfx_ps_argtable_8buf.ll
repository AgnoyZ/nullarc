; SPDX-License-Identifier: MIT
; W10-NM3 synthetic AIR fragment shader: eight constant buffers plus one inline scalar force the
; GFX11 overflow argument-table layout (direct USER_DATA budget 8*2+1 > 16 words).
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f16:16:16-f32:32:32"
target triple = "air64-apple-macosx15.0.0"

define <4 x float> @gfx_ps_argtable_8buf(ptr addrspace(2) readonly align 16 %b0, ptr addrspace(2) readonly align 16 %b1, ptr addrspace(2) readonly align 16 %b2, ptr addrspace(2) readonly align 16 %b3, ptr addrspace(2) readonly align 16 %b4, ptr addrspace(2) readonly align 16 %b5, ptr addrspace(2) readonly align 16 %b6, ptr addrspace(2) readonly align 16 %b7, i32 %gain) {
entry:
  %v0 = load <4 x float>, ptr addrspace(2) %b0, align 16
  %v1 = load <4 x float>, ptr addrspace(2) %b1, align 16
  %v2 = load <4 x float>, ptr addrspace(2) %b2, align 16
  %v3 = load <4 x float>, ptr addrspace(2) %b3, align 16
  %v4 = load <4 x float>, ptr addrspace(2) %b4, align 16
  %v5 = load <4 x float>, ptr addrspace(2) %b5, align 16
  %v6 = load <4 x float>, ptr addrspace(2) %b6, align 16
  %v7 = load <4 x float>, ptr addrspace(2) %b7, align 16
  %s0 = fadd fast <4 x float> %v0, %v1
  %s1 = fadd fast <4 x float> %s0, %v2
  %s2 = fadd fast <4 x float> %s1, %v3
  %s3 = fadd fast <4 x float> %s2, %v4
  %s4 = fadd fast <4 x float> %s3, %v5
  %s5 = fadd fast <4 x float> %s4, %v6
  %s6 = fadd fast <4 x float> %s5, %v7
  %gf = uitofp i32 %gain to float
  %gv0 = insertelement <4 x float> undef, float %gf, i64 0
  %gv1 = insertelement <4 x float> %gv0, float %gf, i64 1
  %gv2 = insertelement <4 x float> %gv1, float %gf, i64 2
  %gv3 = insertelement <4 x float> %gv2, float %gf, i64 3
  %out = fmul fast <4 x float> %s6, %gv3
  ret <4 x float> %out
}

!air.fragment = !{!0}
!0 = !{ptr @gfx_ps_argtable_8buf, !1, !2}
!1 = !{!3}
!2 = !{!4, !5, !6, !7, !8, !9, !10, !11, !12}
!3 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4", !"air.arg_name", !"color"}
!4 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 16, !"air.arg_type_name", !"float4", !"air.arg_name", !"b0"}
!5 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 16, !"air.arg_type_name", !"float4", !"air.arg_name", !"b1"}
!6 = !{i32 2, !"air.buffer", !"air.location_index", i32 2, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 16, !"air.arg_type_name", !"float4", !"air.arg_name", !"b2"}
!7 = !{i32 3, !"air.buffer", !"air.location_index", i32 3, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 16, !"air.arg_type_name", !"float4", !"air.arg_name", !"b3"}
!8 = !{i32 4, !"air.buffer", !"air.location_index", i32 4, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 16, !"air.arg_type_name", !"float4", !"air.arg_name", !"b4"}
!9 = !{i32 5, !"air.buffer", !"air.location_index", i32 5, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 16, !"air.arg_type_name", !"float4", !"air.arg_name", !"b5"}
!10 = !{i32 6, !"air.buffer", !"air.location_index", i32 6, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 16, !"air.arg_type_name", !"float4", !"air.arg_name", !"b6"}
!11 = !{i32 7, !"air.buffer", !"air.location_index", i32 7, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 16, !"air.arg_type_name", !"float4", !"air.arg_name", !"b7"}
!12 = !{i32 8, !"air.arg_type_name", !"uint", !"air.arg_name", !"gain"}
