; Hand-written synthetic AIR fragment shader: Phase 13 3D texture sample in fragment stage.
; Samples a texture3d<float, access::sample> with a perspective-interpolated 3-component UVW
; varying via air.sample_texture_3d.v4f32 and exports the texel to MRT0.
;
; SPDX-License-Identifier: MIT

target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f16:16:16-f32:32:32"
target triple = "air64-apple-macosx15.0.0"

declare { <4 x float>, i8 } @air.sample_texture_3d.v4f32(ptr addrspace(1), ptr addrspace(2), <3 x float>, i1, <3 x i32>, i1, float, float, i32)

define <4 x float> @phase13_gfx_ps_tex3d(<3 x float> %uvw, ptr addrspace(1) %tex, ptr addrspace(2) %samp) {
entry:
  %s = call { <4 x float>, i8 } @air.sample_texture_3d.v4f32(ptr addrspace(1) %tex, ptr addrspace(2) %samp, <3 x float> %uvw, i1 false, <3 x i32> zeroinitializer, i1 false, float 0.000000e+00, float 0.000000e+00, i32 0)
  %texel = extractvalue { <4 x float>, i8 } %s, 0
  ret <4 x float> %texel
}

!air.fragment = !{!0}
!0 = !{ptr @phase13_gfx_ps_tex3d, !1, !2}
!1 = !{!3}
!2 = !{!4, !5, !6}
!3 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4", !"air.arg_name", !"color"}
!4 = !{i32 0, !"air.fragment_input", !"air.center", !"air.perspective", !"air.arg_type_name", !"float3", !"air.arg_name", !"uvw"}
!5 = !{i32 1, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.sample", !"air.arg_type_name", !"texture3d<float, access::sample>", !"air.arg_name", !"tex"}
!6 = !{i32 2, !"air.sampler", !"air.location_index", i32 0, i32 1, !"air.arg_type_name", !"sampler", !"air.arg_name", !"samp"}
