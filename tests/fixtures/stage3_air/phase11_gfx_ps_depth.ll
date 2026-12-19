; Hand-written synthetic AIR fragment shader: Phase 11 depth2d sample in fragment stage.
; Exercises air.sample_depth_2d.f32 with a perspective-interpolated UV varying.
;
; SPDX-License-Identifier: MIT

target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f16:16:16-f32:32:32"
target triple = "air64-apple-macosx15.0.0"

declare { float, i8 } @air.sample_depth_2d.f32(ptr addrspace(1), ptr addrspace(2), i32, <2 x float>, i1, <2 x i32>, i1, float, float, i32)

define <4 x float> @phase11_gfx_ps_depth(<2 x float> %uv, ptr addrspace(1) %dtex, ptr addrspace(2) %samp) {
entry:
  %s = call { float, i8 } @air.sample_depth_2d.f32(ptr addrspace(1) %dtex, ptr addrspace(2) %samp, i32 0, <2 x float> %uv, i1 false, <2 x i32> zeroinitializer, i1 false, float 0.000000e+00, float 0.000000e+00, i32 0)
  %dz = extractvalue { float, i8 } %s, 0
  %v0 = insertelement <4 x float> undef, float %dz, i64 0
  %v1 = insertelement <4 x float> %v0, float %dz, i64 1
  %v2 = insertelement <4 x float> %v1, float %dz, i64 2
  %v3 = insertelement <4 x float> %v2, float %dz, i64 3
  ret <4 x float> %v3
}

!air.fragment = !{!0}
!0 = !{ptr @phase11_gfx_ps_depth, !1, !2}
!1 = !{!3}
!2 = !{!4, !5, !6}
!3 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4", !"air.arg_name", !"color"}
!4 = !{i32 0, !"air.fragment_input", !"air.center", !"air.perspective", !"air.arg_type_name", !"float2", !"air.arg_name", !"uv"}
!5 = !{i32 1, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.sample", !"air.arg_type_name", !"depth2d<float, sample>", !"air.arg_name", !"dtex"}
!6 = !{i32 2, !"air.sampler", !"air.location_index", i32 0, i32 1, !"air.arg_type_name", !"sampler", !"air.arg_name", !"samp"}
