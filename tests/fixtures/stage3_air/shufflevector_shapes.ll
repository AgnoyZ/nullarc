; SPDX-License-Identifier: MIT
;
; Stage 3 Phase 3 fixture: `shufflevector` in its two real spellings.
;
; Apple's compiler emits shufflevector constantly for vector widening, and it always writes the second source as
; `poison` because it only ever selects from the first. The two shapes below are the ones that matter:
;
;   widen3to4   <3 x float> + poison, mask <0,1,2,2>   -- the whole mask is inside the first source, so it is a
;                                                        single nir_swizzle
;   interleave  <2 x i32> + <2 x i32>, mask <0,2,1,3>  -- the mask reaches into the second source, so each lane is
;                                                        selected and then assembled with nir_vec
;
; Both must compile, validate (G1) and reach ACO with zero diagnostics (G2), which is what proves the lowering is
; a real permutation and not a dropped instruction.

target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64"
target triple = "air64_v28-apple-macosx26.7.0"

define void @shuffle_shapes(ptr addrspace(1) noundef readonly %a, ptr addrspace(1) noundef readonly %b, ptr addrspace(1) noundef writeonly %out, i32 noundef %tid) local_unnamed_addr {
entry:
  %idx = zext i32 %tid to i64

  ; A 3-lane load widened to 4 lanes: mask stays inside the first source.
  %pa = getelementptr inbounds <3 x float>, ptr addrspace(1) %a, i64 %idx
  %v3 = load <3 x float>, ptr addrspace(1) %pa, align 4
  %v4 = shufflevector <3 x float> %v3, <3 x float> poison, <4 x i32> <i32 0, i32 1, i32 2, i32 2>
  %sum = fadd <4 x float> %v4, %v4

  ; Two 2-lane loads interleaved: the mask selects from both sources.
  %pb = getelementptr inbounds <2 x i32>, ptr addrspace(1) %b, i64 %idx
  %w0 = load <2 x i32>, ptr addrspace(1) %pb, align 4
  %w1 = shufflevector <2 x i32> %w0, <2 x i32> %w0, <4 x i32> <i32 0, i32 2, i32 1, i32 3>

  ; Both results are consumed, so neither can be dead-code eliminated before the gates see it.
  %c0 = extractelement <4 x float> %sum, i64 0
  %c1 = extractelement <4 x float> %sum, i64 3
  %f = fadd float %c0, %c1
  %i0 = extractelement <4 x i32> %w1, i64 0
  %i1 = extractelement <4 x i32> %w1, i64 3
  %s = add i32 %i0, %i1
  %fi = fptoui float %f to i32
  %r = add i32 %s, %fi

  %q = getelementptr inbounds i32, ptr addrspace(1) %out, i64 %idx
  store i32 %r, ptr addrspace(1) %q, align 4
  ret void
}

!air.kernel = !{!0}
!0 = !{ptr @shuffle_shapes, !1, !2}
!1 = !{}
!2 = !{!3, !4, !5, !6}
!3 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_name", !"float", !"air.arg_name", !"a"}
!4 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"b"}
!5 = !{i32 2, !"air.buffer", !"air.location_index", i32 2, i32 1, !"air.write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"out"}
!6 = !{i32 3, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"tid"}
