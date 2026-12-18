; Hand-written synthetic AIR fragment shader: textured 2D quad with opacity tint (gfx_ps_textured_quad).
; Interpolates UV varying (VARYING_SLOT_VAR0), samples a 2D texture via Set-0 T#/S#, multiplies by
; constant-buffer RGBA tint/opacity, and exports MRT0 (FRAG_RESULT_DATA0).
;
; SPDX-License-Identifier: MIT

target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f16:16:16-f32:32:32"
target triple = "air64-apple-macosx15.0.0"

declare { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1), ptr addrspace(2), <2 x float>, i1, <2 x i32>, i1, float, float, i32)

define <4 x float> @gfx_ps_textured_quad(<2 x float> %uv, ptr addrspace(1) %tex, ptr addrspace(2) %samp, ptr addrspace(2) readonly align 16 %tint_buf) {
entry:
  %smp = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %tex, ptr addrspace(2) %samp, <2 x float> %uv, i1 false, <2 x i32> zeroinitializer, i1 false, float 0.000000e+00, float 0.000000e+00, i32 0)
  %texel = extractvalue { <4 x float>, i8 } %smp, 0
  %tint = load <4 x float>, ptr addrspace(2) %tint_buf, align 16
  %out = fmul fast <4 x float> %texel, %tint
  ret <4 x float> %out
}

!air.fragment = !{!0}
!0 = !{ptr @gfx_ps_textured_quad, !1, !2}
!1 = !{!3}
!2 = !{!4, !5, !6, !7}
!3 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4", !"air.arg_name", !"color"}
!4 = !{i32 0, !"air.fragment_input", !"air.center", !"air.perspective", !"air.arg_type_name", !"float2", !"air.arg_name", !"uv"}
!5 = !{i32 1, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.sample", !"air.arg_type_name", !"texture2d<float, access::sample>", !"air.arg_name", !"tex"}
!6 = !{i32 2, !"air.sampler", !"air.location_index", i32 0, i32 1, !"air.arg_type_name", !"sampler", !"air.arg_name", !"samp"}
!7 = !{i32 3, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 16, !"air.arg_type_name", !"float4", !"air.arg_name", !"tint_buf"}
