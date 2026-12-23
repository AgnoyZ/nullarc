; Hand-written synthetic AIR fragment shader (Wave 15 W15-NM2): multi-texture + multi-sampler +
; fragment-bytes uniform buffer. Samples two 2D textures with two distinct samplers, adds the
; texels, scales by a 16-byte [[buffer(0)]] constant block (setFragmentBytes), and exports MRT0.
;
; SPDX-License-Identifier: MIT

target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f16:16:16-f32:32:32"
target triple = "air64-apple-macosx15.0.0"

declare { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1), ptr addrspace(2), <2 x float>, i1, <2 x i32>, i1, float, float, i32)

define <4 x float> @wave15_ps_multitex(<2 x float> %uv, ptr addrspace(1) %tex0, ptr addrspace(1) %tex1, ptr addrspace(2) %samp0, ptr addrspace(2) %samp1, ptr addrspace(2) readonly align 16 %mix_buf) {
entry:
  %s0 = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %tex0, ptr addrspace(2) %samp0, <2 x float> %uv, i1 false, <2 x i32> zeroinitializer, i1 false, float 0.000000e+00, float 0.000000e+00, i32 0)
  %t0 = extractvalue { <4 x float>, i8 } %s0, 0
  %s1 = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %tex1, ptr addrspace(2) %samp1, <2 x float> %uv, i1 false, <2 x i32> zeroinitializer, i1 false, float 0.000000e+00, float 0.000000e+00, i32 0)
  %t1 = extractvalue { <4 x float>, i8 } %s1, 0
  %mix = load <4 x float>, ptr addrspace(2) %mix_buf, align 16
  %sum = fadd fast <4 x float> %t0, %t1
  %out = fmul fast <4 x float> %sum, %mix
  ret <4 x float> %out
}

!air.fragment = !{!0}
!0 = !{ptr @wave15_ps_multitex, !1, !2}
!1 = !{!3}
!2 = !{!4, !5, !6, !7, !8, !9}
!3 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4", !"air.arg_name", !"color"}
!4 = !{i32 0, !"air.fragment_input", !"air.center", !"air.perspective", !"air.arg_type_name", !"float2", !"air.arg_name", !"uv"}
!5 = !{i32 1, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.sample", !"air.arg_type_name", !"texture2d<float, access::sample>", !"air.arg_name", !"tex0"}
!6 = !{i32 2, !"air.texture", !"air.location_index", i32 1, i32 1, !"air.sample", !"air.arg_type_name", !"texture2d<float, access::sample>", !"air.arg_name", !"tex1"}
!7 = !{i32 3, !"air.sampler", !"air.location_index", i32 0, i32 1, !"air.arg_type_name", !"sampler", !"air.arg_name", !"samp0"}
!8 = !{i32 4, !"air.sampler", !"air.location_index", i32 1, i32 1, !"air.arg_type_name", !"sampler", !"air.arg_name", !"samp1"}
!9 = !{i32 5, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 16, !"air.arg_type_name", !"float4", !"air.arg_name", !"mix_buf"}
