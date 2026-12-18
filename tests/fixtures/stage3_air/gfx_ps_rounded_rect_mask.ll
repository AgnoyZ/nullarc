; Hand-written synthetic AIR fragment shader: SDF rounded-rect clip with premultiplied alpha (gfx_ps_rounded_rect_mask).
; Core WindowServer G1b archetype: computes analytic rounded-rectangle signed distance from [[position]] +
; constant-buffer (center, half_size, radius, aa_width, rgba), applies smooth anti-aliased coverage, discards
; fully transparent pixels outside the corner radius, and exports premultiplied RGBA to MRT0.
;
; SPDX-License-Identifier: MIT

target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f16:16:16-f32:32:32"
target triple = "air64-apple-macosx15.0.0"

%struct.rounded_rect_params = type { <4 x float>, <4 x float>, <4 x float> }

declare float @air.fast_fabs.f32(float)
declare float @air.fast_fmax.f32(float, float)
declare float @air.fast_fmin.f32(float, float)
declare float @air.fast_sqrt.f32(float)
declare float @air.fast_saturate.f32(float)
declare void @air.discard_fragment()

define <4 x float> @gfx_ps_rounded_rect_mask(<4 x float> %frag_pos, ptr addrspace(2) readonly align 16 %params) {
entry:
  ; field 0 = (center.x, center.y, half_w, half_h)
  ; field 1 = (radius, inv_aa, 0, 0)
  ; field 2 = (r, g, b, a)
  %geom = load <4 x float>, ptr addrspace(2) %params, align 16
  %rad_ptr = getelementptr inbounds %struct.rounded_rect_params, ptr addrspace(2) %params, i64 0, i32 1
  %rad_v = load <4 x float>, ptr addrspace(2) %rad_ptr, align 16
  %col_ptr = getelementptr inbounds %struct.rounded_rect_params, ptr addrspace(2) %params, i64 0, i32 2
  %col = load <4 x float>, ptr addrspace(2) %col_ptr, align 16

  %px = extractelement <4 x float> %frag_pos, i64 0
  %py = extractelement <4 x float> %frag_pos, i64 1
  %cx = extractelement <4 x float> %geom, i64 0
  %cy = extractelement <4 x float> %geom, i64 1
  %hw = extractelement <4 x float> %geom, i64 2
  %hh = extractelement <4 x float> %geom, i64 3
  %rad = extractelement <4 x float> %rad_v, i64 0
  %inv_aa = extractelement <4 x float> %rad_v, i64 1

  %dx = fsub fast float %px, %cx
  %dy = fsub fast float %py, %cy
  %adx = call float @air.fast_fabs.f32(float %dx)
  %ady = call float @air.fast_fabs.f32(float %dy)

  %bw = fsub fast float %hw, %rad
  %bh = fsub fast float %hh, %rad
  %qx = fsub fast float %adx, %bw
  %qy = fsub fast float %ady, %bh

  %ox = call float @air.fast_fmax.f32(float %qx, float 0.000000e+00)
  %oy = call float @air.fast_fmax.f32(float %qy, float 0.000000e+00)
  %ox2 = fmul fast float %ox, %ox
  %oy2 = fmul fast float %oy, %oy
  %len2 = fadd fast float %ox2, %oy2
  %out_d = call float @air.fast_sqrt.f32(float %len2)

  %qmax = call float @air.fast_fmax.f32(float %qx, float %qy)
  %in_d = call float @air.fast_fmin.f32(float %qmax, float 0.000000e+00)
  %sum_d = fadd fast float %out_d, %in_d
  %sdf = fsub fast float %sum_d, %rad

  %neg_sdf = fsub fast float 5.000000e-01, %sdf
  %t = fmul fast float %neg_sdf, %inv_aa
  %cov = call float @air.fast_saturate.f32(float %t)

  %outside = fcmp ole float %cov, 0.000000e+00
  br i1 %outside, label %do_discard, label %emit

do_discard:
  call void @air.discard_fragment()
  br label %emit

emit:
  %ca = extractelement <4 x float> %col, i64 3
  %alpha = fmul fast float %ca, %cov
  %cr = extractelement <4 x float> %col, i64 0
  %cg = extractelement <4 x float> %col, i64 1
  %cb = extractelement <4 x float> %col, i64 2
  %pr = fmul fast float %cr, %alpha
  %pg = fmul fast float %cg, %alpha
  %pb = fmul fast float %cb, %alpha

  %o0 = insertelement <4 x float> undef, float %pr, i64 0
  %o1 = insertelement <4 x float> %o0, float %pg, i64 1
  %o2 = insertelement <4 x float> %o1, float %pb, i64 2
  %out = insertelement <4 x float> %o2, float %alpha, i64 3
  ret <4 x float> %out
}

!air.fragment = !{!0}
!0 = !{ptr @gfx_ps_rounded_rect_mask, !1, !2}
!1 = !{!3}
!2 = !{!4, !5}
!3 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4", !"air.arg_name", !"color"}
!4 = !{i32 0, !"air.position", !"air.center", !"air.no_perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"frag_pos"}
!5 = !{i32 1, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 48, !"air.arg_type_name", !"rounded_rect_params", !"air.arg_name", !"params"}
