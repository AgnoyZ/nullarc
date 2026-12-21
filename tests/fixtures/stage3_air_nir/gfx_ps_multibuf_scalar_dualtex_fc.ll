; SPDX-License-Identifier: MIT
; W10-NM3 synthetic AIR fragment shader: two sampled 2D textures + two MTL texture/sampler slots,
; two constant buffers (tint + params), an inline uint scalar, and a float/bool function constant pair.
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f16:16:16-f32:32:32"
target triple = "air64-apple-macosx15.0.0"

@fc_gain.MTL_FC_INIT_0_f = internal addrspace(2) externally_initialized constant float undef, section "air.fc_initializer", align 4
@fc_enable.MTL_FC_INIT_1_b = internal addrspace(2) externally_initialized constant i8 undef, section "air.fc_initializer", align 1

declare { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1), ptr addrspace(2), <2 x float>, i1, <2 x i32>, i1, float, float, i32)

define <4 x float> @gfx_ps_multibuf_scalar_dualtex_fc(ptr addrspace(1) %tex0, ptr addrspace(2) %samp0, ptr addrspace(1) %tex1, ptr addrspace(2) %samp1, <2 x float> %uv, ptr addrspace(2) readonly align 16 %tint_buf, ptr addrspace(2) readonly align 16 %params_buf, i32 %gain) {
entry:
  %s0 = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %tex0, ptr addrspace(2) %samp0, <2 x float> %uv, i1 false, <2 x i32> zeroinitializer, i1 false, float 0.000000e+00, float 0.000000e+00, i32 0)
  %a = extractvalue { <4 x float>, i8 } %s0, 0
  %s1 = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %tex1, ptr addrspace(2) %samp1, <2 x float> %uv, i1 false, <2 x i32> zeroinitializer, i1 false, float 0.000000e+00, float 0.000000e+00, i32 0)
  %b = extractvalue { <4 x float>, i8 } %s1, 0
  %tint = load <4 x float>, ptr addrspace(2) %tint_buf, align 16
  %par = load <4 x float>, ptr addrspace(2) %params_buf, align 16
  %gainf = uitofp i32 %gain to float
  %fc = load float, ptr addrspace(2) @fc_gain.MTL_FC_INIT_0_f, align 4
  %fcb = load i8, ptr addrspace(2) @fc_enable.MTL_FC_INIT_1_b, align 1
  %fcbf = uitofp i8 %fcb to float
  %g0 = fmul fast float %gainf, %fc
  %g = fadd fast float %g0, %fcbf
  %gv0 = insertelement <4 x float> undef, float %g, i64 0
  %gv1 = insertelement <4 x float> %gv0, float %g, i64 1
  %gv2 = insertelement <4 x float> %gv1, float %g, i64 2
  %gv3 = insertelement <4 x float> %gv2, float %g, i64 3
  %sum = fadd fast <4 x float> %a, %b
  %mul = fmul fast <4 x float> %sum, %tint
  %mul2 = fmul fast <4 x float> %mul, %par
  %out = fmul fast <4 x float> %mul2, %gv3
  ret <4 x float> %out
}

!air.fragment = !{!0}
!0 = !{ptr @gfx_ps_multibuf_scalar_dualtex_fc, !1, !2}
!1 = !{!3}
!2 = !{!4, !5, !6, !7, !8, !9, !10, !11}
!3 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4", !"air.arg_name", !"color"}
!4 = !{i32 0, !"air.fragment_input", !"air.center", !"air.perspective", !"air.arg_type_name", !"float2", !"air.arg_name", !"uv"}
!5 = !{i32 1, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.sample", !"air.arg_type_name", !"texture2d<float, access::sample>", !"air.arg_name", !"tex0"}
!6 = !{i32 2, !"air.sampler", !"air.location_index", i32 0, i32 1, !"air.arg_type_name", !"sampler", !"air.arg_name", !"samp0"}
!7 = !{i32 3, !"air.texture", !"air.location_index", i32 1, i32 1, !"air.sample", !"air.arg_type_name", !"texture2d<float, access::sample>", !"air.arg_name", !"tex1"}
!8 = !{i32 4, !"air.sampler", !"air.location_index", i32 1, i32 1, !"air.arg_type_name", !"sampler", !"air.arg_name", !"samp1"}
!9 = !{i32 5, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 16, !"air.arg_type_name", !"float4", !"air.arg_name", !"tint_buf"}
!10 = !{i32 6, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 16, !"air.arg_type_name", !"float4", !"air.arg_name", !"params_buf"}
!11 = !{i32 7, !"air.arg_type_name", !"uint", !"air.arg_name", !"gain"}
!12 = !{ptr addrspace(2) @fc_gain.MTL_FC_INIT_0_f, !"float", !"gain_fc", i32 0, i1 true}
!13 = !{ptr addrspace(2) @fc_enable.MTL_FC_INIT_1_b, !"bool", !"enable_fc", i32 1, i1 false}
!air.function_constants = !{!12, !13}
