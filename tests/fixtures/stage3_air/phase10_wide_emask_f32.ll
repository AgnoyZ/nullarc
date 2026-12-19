; Hand-written synthetic AIR compute module: Phase 10 pure-buffer wide-vector + edge-masked load/store lowering.
; Exercises wide-vector air.convert (v16f16 -> v16f32), wide splat/literal, llvm.agx3.edgecheck,
; llvm.agx3.load.with.emask, llvm.agx3.store.with.emask, and llvm.agx3.yield.
;
; SPDX-License-Identifier: MIT

target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f16:16:16-f32:32:32"
target triple = "air64-apple-macosx15.0.0"

declare i16 @llvm.agx3.edgecheck(i32, i32, i32)
declare <4 x float> @llvm.agx3.load.with.emask.p1.v4f32(ptr addrspace(1), i16, i16)
declare void @llvm.agx3.store.with.emask.p1.v4f32(ptr addrspace(1), <4 x float>, i16, i16)
declare void @llvm.agx3.yield()
declare <16 x float> @air.convert.f.v16f32.f.v16f16(<16 x half>)

define void @phase10_wide_emask_f32(ptr addrspace(1) %in_h, ptr addrspace(1) %in_f, ptr addrspace(1) %out, i32 %n, i32 %gid) {
entry:
  %emask = call i16 @llvm.agx3.edgecheck(i32 %gid, i32 0, i32 %n)
  %gid64 = zext i32 %gid to i64
  %pf = getelementptr inbounds <4 x float>, ptr addrspace(1) %in_f, i64 %gid64
  %v4 = call <4 x float> @llvm.agx3.load.with.emask.p1.v4f32(ptr addrspace(1) %pf, i16 %emask, i16 15)
  %v0 = extractelement <4 x float> %v4, i64 0
  %ph = getelementptr inbounds <16 x half>, ptr addrspace(1) %in_h, i64 %gid64
  %hv = load <16 x half>, ptr addrspace(1) %ph, align 32
  %fv = call <16 x float> @air.convert.f.v16f32.f.v16f16(<16 x half> %hv)
  %f0 = extractelement <16 x float> %fv, i64 0
  %f15 = extractelement <16 x float> %fv, i64 15
  %sp = fadd <8 x float> splat (float 1.000000e+00), <float 0.000000e+00, float 1.000000e+00, float 2.000000e+00, float 3.000000e+00, float 4.000000e+00, float 5.000000e+00, float 6.000000e+00, float 7.000000e+00>
  %s7 = extractelement <8 x float> %sp, i64 7
  %sum0 = fadd float %v0, %f0
  %sum1 = fadd float %sum0, %f15
  %sum2 = fadd float %sum1, %s7
  %r0 = insertelement <4 x float> %v4, float %sum2, i64 0
  call void @llvm.agx3.yield()
  %po = getelementptr inbounds <4 x float>, ptr addrspace(1) %out, i64 %gid64
  call void @llvm.agx3.store.with.emask.p1.v4f32(ptr addrspace(1) %po, <4 x float> %r0, i16 %emask, i16 15)
  ret void
}

!air.kernel = !{!0}
!0 = !{ptr @phase10_wide_emask_f32, !1, !2}
!1 = !{}
!2 = !{!3, !4, !5, !6, !7}
!3 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 32, !"air.arg_type_align_size", i32 32, !"air.arg_type_name", !"half16", !"air.arg_name", !"in_h"}
!4 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"float4", !"air.arg_name", !"in_f"}
!5 = !{i32 2, !"air.buffer", !"air.location_index", i32 2, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"float4", !"air.arg_name", !"out"}
!6 = !{i32 3, !"air.arg_type_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"n"}
!7 = !{i32 4, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"gid"}
