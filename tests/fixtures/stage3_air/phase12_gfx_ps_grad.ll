; Hand-written synthetic AIR fragment shader: Phase 12 explicit-gradient 2D texture sample.
; Calls air.sample_texture_2d_grad.v4f32 with a perspective UV varying and constant screen-space
; derivatives, then exports the sampled texel to MRT0. Requires --allow-textures at frontend time.
;
; SPDX-License-Identifier: MIT

target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f16:16:16-f32:32:32"
target triple = "air64-apple-macosx15.0.0"

declare { <4 x float>, i8 } @air.sample_texture_2d_grad.v4f32(ptr addrspace(1), ptr addrspace(2), <2 x float>, <2 x float>, <2 x float>, float, i1, <2 x i32>, i32)

define <4 x float> @phase12_gfx_ps_grad(<2 x float> %uv, ptr addrspace(1) %tex, ptr addrspace(2) %samp) {
entry:
  %dx0 = insertelement <2 x float> undef, float 6.250000e-02, i64 0
  %dx = insertelement <2 x float> %dx0, float 0.000000e+00, i64 1
  %dy0 = insertelement <2 x float> undef, float 0.000000e+00, i64 0
  %dy = insertelement <2 x float> %dy0, float 6.250000e-02, i64 1
  %s = call { <4 x float>, i8 } @air.sample_texture_2d_grad.v4f32(ptr addrspace(1) %tex, ptr addrspace(2) %samp, <2 x float> %uv, <2 x float> %dx, <2 x float> %dy, float 0.000000e+00, i1 false, <2 x i32> zeroinitializer, i32 0)
  %texel = extractvalue { <4 x float>, i8 } %s, 0
  ret <4 x float> %texel
}

!air.fragment = !{!0}
!0 = !{ptr @phase12_gfx_ps_grad, !1, !2}
!1 = !{!3}
!2 = !{!4, !5, !6}
!3 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4", !"air.arg_name", !"color"}
!4 = !{i32 0, !"air.fragment_input", !"air.center", !"air.perspective", !"air.arg_type_name", !"float2", !"air.arg_name", !"uv"}
!5 = !{i32 1, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.sample", !"air.arg_type_name", !"texture2d<float, access::sample>", !"air.arg_name", !"tex"}
!6 = !{i32 2, !"air.sampler", !"air.location_index", i32 0, i32 1, !"air.arg_type_name", !"sampler", !"air.arg_name", !"samp"}
