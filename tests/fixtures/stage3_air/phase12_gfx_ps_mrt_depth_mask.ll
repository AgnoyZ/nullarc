; Hand-written synthetic AIR fragment shader: Phase 12 depth + sample_mask outputs and
; air.sample_mask_in input. Exports MRT0 color, [[depth(any)]] and [[sample_mask]] from
; sample_mask_in, exercising SAMPLE_COVERAGE_ENA (bit 14) and DB_SHADER_CONTROL Z/MASK exports.
;
; SPDX-License-Identifier: MIT

target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f16:16:16-f32:32:32"
target triple = "air64-apple-macosx15.0.0"

define <{ <4 x float>, float, i32 }> @phase12_gfx_ps_mrt_depth_mask(<2 x float> %uv, i32 %smask) {
entry:
  %u = extractelement <2 x float> %uv, i64 0
  %v = extractelement <2 x float> %uv, i64 1
  %c0 = insertelement <4 x float> undef, float %u, i64 0
  %c1 = insertelement <4 x float> %c0, float %v, i64 1
  %c2 = insertelement <4 x float> %c1, float 0.000000e+00, i64 2
  %color = insertelement <4 x float> %c2, float 1.000000e+00, i64 3
  %depth = fadd fast float %u, %v
  %mask = and i32 %smask, 255
  %r0 = insertvalue <{ <4 x float>, float, i32 }> undef, <4 x float> %color, 0
  %r1 = insertvalue <{ <4 x float>, float, i32 }> %r0, float %depth, 1
  %r2 = insertvalue <{ <4 x float>, float, i32 }> %r1, i32 %mask, 2
  ret <{ <4 x float>, float, i32 }> %r2
}

!air.fragment = !{!0}
!0 = !{ptr @phase12_gfx_ps_mrt_depth_mask, !1, !2}
!1 = !{!3, !4, !5}
!2 = !{!6, !7}
!3 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4", !"air.arg_name", !"color"}
!4 = !{!"air.depth", !"air.arg_type_name", !"float", !"air.arg_name", !"depth"}
!5 = !{!"air.sample_mask", !"air.arg_type_name", !"uint", !"air.arg_name", !"coverage"}
!6 = !{i32 0, !"air.fragment_input", !"air.center", !"air.perspective", !"air.arg_type_name", !"float2", !"air.arg_name", !"uv"}
!7 = !{i32 1, !"air.sample_mask_in", !"air.arg_type_name", !"uint", !"air.arg_name", !"smask"}
