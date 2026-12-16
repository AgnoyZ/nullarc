; SPDX-License-Identifier: MIT
;
; Stage 3 Phase 3 fixture: the generic pure-compute AIR intrinsic family.
;
; Each call below is one of the intrinsics the Phase 2 After histogram ranked highest, and each is a pure function
; with an exact NIR equivalent. The point of the fixture is that every one of them is a *table entry* rather than a
; special case: the operation word selects the lowering and the type suffix selects the width, so the same code
; path serves air.fast_fmax.f32 and air.fast_fmax.v4f32.
;
;   air.convert.*          signed/unsigned/float conversions, scalar and vector
;   air.is_uniform.*       whether every active lane holds the same value
;   air.min / air.max      integer and float, scalar and vector
;   air.fmin / air.fmax    float min/max
;   air.dot.*              vector dot product to a scalar
;   air.clamp.*            clamp between two bounds
;   air.abs / air.fabs     absolute value
;   air.fma.*              fused multiply-add
;   air.sqrt / air.rsqrt   square root and reciprocal square root
;
; Everything is consumed by a single store, so nothing is dead before the gates run.

target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v32:32:32-v64:64:64"
target triple = "air64_v28-apple-macosx26.7.0"

declare float @air.convert.f.f32.s.i8(i8)
declare i32 @air.convert.s.i32.f.f32(float)
declare float @air.convert.f.f32.u.i16(i16)
declare <4 x float> @air.convert.f.v4f32.f.v4f16(<4 x half>)
declare i1 @air.is_uniform.i32(i32)
declare i32 @air.min.u.i32(i32, i32)
declare i32 @air.max.s.i32(i32, i32)
declare float @air.fmin.f32(float, float)
declare float @air.fmax.f32(float, float)
declare half @air.dot.v4f16(<4 x half>, <4 x half>)
declare float @air.clamp.f32(float, float, float)
declare float @air.fast_fabs.f32(float)
declare float @air.fma.f32(float, float, float)
declare float @air.fast_sqrt.f32(float)
declare float @air.fast_rsqrt.f32(float)
declare float @air.fast_fmax.f32(float, float)

define void @air_math_family(ptr addrspace(1) noundef readonly %in, ptr addrspace(1) noundef writeonly %out, i32 noundef %tid) local_unnamed_addr {
entry:
  %idx = zext i32 %tid to i64
  %p = getelementptr inbounds i32, ptr addrspace(1) %in, i64 %idx
  %raw = load i32, ptr addrspace(1) %p, align 4
  %raw16 = trunc i32 %raw to i16
  %raw8 = trunc i32 %raw to i8

  ; --- air.convert: three scalar kinds and one vector widening ---
  %f_from_s = call float @air.convert.f.f32.s.i8(i8 %raw8)
  %i_from_f = call i32 @air.convert.s.i32.f.f32(float %f_from_s)
  %f_from_u = call float @air.convert.f.f32.u.i16(i16 %raw16)

  ; --- air.min / air.max / air.fmin / air.fmax ---
  %mn = call i32 @air.min.u.i32(i32 %i_from_f, i32 %raw)
  %mx = call i32 @air.max.s.i32(i32 %mn, i32 %raw)
  %fl = call float @air.fmin.f32(float %f_from_s, float %f_from_u)
  %fh = call float @air.fmax.f32(float %fl, float %f_from_u)

  ; --- air.clamp / air.abs / air.fma / air.sqrt / air.rsqrt ---
  %cl = call float @air.clamp.f32(float %fh, float 0.000000e+00, float 1.000000e+00)
  %ab = call float @air.fast_fabs.f32(float %cl)
  %fm = call float @air.fma.f32(float %ab, float %ab, float %ab)
  %sq = call float @air.fast_sqrt.f32(float %fm)
  %rs = call float @air.fast_rsqrt.f32(float %sq)
  %fq = call float @air.fast_fmax.f32(float %rs, float %sq)

  ; --- air.dot on a 4-lane half vector ---
  %h = fptrunc float %fq to half
  %hv = insertelement <4 x half> poison, half %h, i64 0
  %hv1 = insertelement <4 x half> %hv, half %h, i64 1
  %hv2 = insertelement <4 x half> %hv1, half %h, i64 2
  %hv3 = insertelement <4 x half> %hv2, half %h, i64 3
  %dp = call half @air.dot.v4f16(<4 x half> %hv3, <4 x half> %hv3)
  %dpf = fpext half %dp to float

  ; --- air.is_uniform: a branch on whether the wave agrees ---
  %uni = call i1 @air.is_uniform.i32(i32 %raw)
  %sel = select i1 %uni, float %dpf, float %fq

  ; --- air.convert on a vector ---
  %hv4 = insertelement <4 x half> %hv3, half %h, i64 0
  %vf = call <4 x float> @air.convert.f.v4f32.f.v4f16(<4 x half> %hv4)
  %c0 = extractelement <4 x float> %vf, i64 0
  %c3 = extractelement <4 x float> %vf, i64 3
  %vsum = fadd float %c0, %c3

  %total = fadd float %sel, %vsum
  %bits = bitcast float %total to i32
  %res = add i32 %bits, %mx

  %q = getelementptr inbounds i32, ptr addrspace(1) %out, i64 %idx
  store i32 %res, ptr addrspace(1) %q, align 4
  ret void
}

!air.kernel = !{!0}
!0 = !{ptr @air_math_family, !1, !2}
!1 = !{}
!2 = !{!3, !4, !5}
!3 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"in"}
!4 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"out"}
!5 = !{i32 2, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"tid"}
