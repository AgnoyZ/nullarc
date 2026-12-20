; Hand-written synthetic AIR vertex shader: Phase 14 clip distance / render-target layer / viewport index.
; Exports clip-space position, one float2 varying, a 4-component clip distance (clip0..clip3), a
; render_target_array_index (layer) and a viewport_array_index. The GFX11 NGG-VS lowering exports clip
; distances into VARYING_SLOT_CLIP_DIST0/1 and layer/viewport into their dedicated slots; the runtime
; graphics loader stays fail-closed before dlopen on these unverified outputs.
;
; SPDX-License-Identifier: MIT

target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f16:16:16-f32:32:32"
target triple = "air64-apple-macosx15.0.0"

define <{ <4 x float>, <2 x float>, <4 x float>, i32, i32 }> @phase14_gfx_vs_clip_layer(i32 %vid, <3 x float> %pos, <2 x float> %uv) {
entry:
  %px = extractelement <3 x float> %pos, i64 0
  %py = extractelement <3 x float> %pos, i64 1
  %pz = extractelement <3 x float> %pos, i64 2
  %p0 = insertelement <4 x float> undef, float %px, i64 0
  %p1 = insertelement <4 x float> %p0, float %py, i64 1
  %p2 = insertelement <4 x float> %p1, float %pz, i64 2
  %p3 = insertelement <4 x float> %p2, float 1.000000e+00, i64 3

  %vidf = uitofp i32 %vid to float
  %bias = fmul fast float %vidf, 1.000000e-04
  %u0 = extractelement <2 x float> %uv, i64 0
  %v0 = extractelement <2 x float> %uv, i64 1
  %u = fadd fast float %u0, %bias
  %uv0 = insertelement <2 x float> undef, float %u, i64 0
  %uv1 = insertelement <2 x float> %uv0, float %v0, i64 1

  %neg = fneg fast float %vidf
  %c0 = insertelement <4 x float> undef, float %neg, i64 0
  %c1 = insertelement <4 x float> %c0, float 0.000000e+00, i64 1
  %c2 = insertelement <4 x float> %c1, float 0.000000e+00, i64 2
  %c3 = insertelement <4 x float> %c2, float 0.000000e+00, i64 3

  %layer = and i32 %vid, 1
  %viewport = and i32 %vid, 3

  %r0 = insertvalue <{ <4 x float>, <2 x float>, <4 x float>, i32, i32 }> undef, <4 x float> %p3, 0
  %r1 = insertvalue <{ <4 x float>, <2 x float>, <4 x float>, i32, i32 }> %r0, <2 x float> %uv1, 1
  %r2 = insertvalue <{ <4 x float>, <2 x float>, <4 x float>, i32, i32 }> %r1, <4 x float> %c3, 2
  %r3 = insertvalue <{ <4 x float>, <2 x float>, <4 x float>, i32, i32 }> %r2, i32 %layer, 3
  %r4 = insertvalue <{ <4 x float>, <2 x float>, <4 x float>, i32, i32 }> %r3, i32 %viewport, 4
  ret <{ <4 x float>, <2 x float>, <4 x float>, i32, i32 }> %r4
}

!air.vertex = !{!0}
!0 = !{ptr @phase14_gfx_vs_clip_layer, !1, !2}
!1 = !{!3, !4, !5, !6, !7}
!2 = !{!8, !9, !10}
!3 = !{!"air.position", !"air.arg_type_name", !"float4", !"air.arg_name", !"position"}
!4 = !{!"air.vertex_output", !"air.arg_type_name", !"float2", !"air.arg_name", !"uv"}
!5 = !{!"air.clip_distance", !"air.arg_type_name", !"float4", !"air.arg_name", !"clip"}
!6 = !{!"air.render_target_array_index", !"air.arg_type_name", !"uint", !"air.arg_name", !"layer"}
!7 = !{!"air.viewport_array_index", !"air.arg_type_name", !"uint", !"air.arg_name", !"viewport"}
!8 = !{i32 0, !"air.vertex_id", !"air.arg_type_name", !"uint", !"air.arg_name", !"vid"}
!9 = !{i32 1, !"air.vertex_input", !"air.location_index", i32 0, i32 1, !"air.arg_type_name", !"float3", !"air.arg_name", !"pos"}
!10 = !{i32 2, !"air.vertex_input", !"air.location_index", i32 1, i32 1, !"air.arg_type_name", !"float2", !"air.arg_name", !"uv"}
