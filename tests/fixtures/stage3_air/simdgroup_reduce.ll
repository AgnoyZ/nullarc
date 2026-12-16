; SPDX-License-Identifier: MIT
;
; Stage 3 Phase 1 fixture: simdgroup_reduce, the 32-lane reduction shape Apple's Metal compiler emits for
; tools/native_compute_kernels/wave32_reduce_u32.comp.
;
; Two reductions are expressed the two ways real AIR expresses them, because they lower through different ACO
; paths and both are in scope:
;
;   * air.simd_sum.f32          a whole-simdgroup reduction, which becomes nir_intrinsic_reduce and ACO's
;                               p_reduce (a ds_bpermute/ds_swizzle tree, no LDS allocation of its own);
;   * air.simdgroup.barrier     the subgroup barrier MPS kernels use around their shared-memory exchange.
;
; The threadgroup-memory part is a real LDS tree reduction with air.wg.barrier, so this one fixture exercises
; LDS, both barrier scopes and the subgroup reduction together -- the combination Phase 0 §7.2 named as the
; first kernel that needs LDS and a barrier.
;
; Provenance: the intrinsic set and argument metadata follow the AIR text cache's real simdgroup kernels
; (air.simdgroup.barrier(i32 2, i32 4), air.simd_sum.f32, air.wg.barrier(i32 2, i32 1) are the dominant spellings
; across the 9,600 cached modules). The body is the reference kernel's, written out here so the fixture carries
; no Apple IR.
;
; The 48x1x1 case is the one where the Vulkan pin is illegal today and RADV_PERFTEST=coop_matrix_balancing is
; needed; the NIR path has no such constraint because wave_size is an explicit aco_shader_info field. The same
; fixture is compiled at both 64x1x1 and 48x1x1 to show that.

target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64_v28-apple-macosx26.7.0"

@sdata = internal addrspace(3) global [64 x i32] zeroinitializer, align 4

; Function Attrs: convergent mustprogress nounwind
define void @simdgroup_reduce(ptr addrspace(1) noundef readonly captures(none) "air-buffer-no-alias" %src, ptr addrspace(1) noundef writeonly captures(none) "air-buffer-no-alias" %dst, i32 noundef %count, i32 noundef %tid, i32 noundef %gid, i32 noundef %wg) local_unnamed_addr #0 {
entry:
  %in = icmp ult i32 %gid, %count
  br i1 %in, label %load, label %zero
load:
  %idx = zext i32 %gid to i64
  %sp = getelementptr inbounds i32, ptr addrspace(1) %src, i64 %idx
  %v = load i32, ptr addrspace(1) %sp, align 4
  br label %stage
zero:
  br label %stage
stage:
  %val = phi i32 [ %v, %load ], [ 0, %zero ]
  %slot = zext i32 %tid to i64
  %lp = getelementptr inbounds [64 x i32], ptr addrspace(3) @sdata, i64 0, i64 %slot
  store i32 %val, ptr addrspace(3) %lp, align 4
  call void @air.wg.barrier(i32 2, i32 1)
  %r0 = load i32, ptr addrspace(3) %lp, align 4
  call void @air.simdgroup.barrier(i32 2, i32 4)
  %sum = call i32 @air.simd_sum.u.i32(i32 %r0)
  %is0 = icmp eq i32 %tid, 0
  br i1 %is0, label %out, label %done
out:
  %widx = zext i32 %wg to i64
  %dp = getelementptr inbounds i32, ptr addrspace(1) %dst, i64 %widx
  store i32 %sum, ptr addrspace(1) %dp, align 4
  br label %done
done:
  ret void
}

declare void @air.wg.barrier(i32, i32) local_unnamed_addr
declare void @air.simdgroup.barrier(i32, i32) local_unnamed_addr
declare i32 @air.simd_sum.u.i32(i32) local_unnamed_addr

attributes #0 = { convergent mustprogress nounwind "frame-pointer"="all" "no-builtins" "no-trapping-math"="true" "stack-protector-buffer-size"="8" "unsafe-fp-math"="true" }

!llvm.module.flags = !{!0, !1, !2, !3, !4, !5, !6, !7}
!llvm.ident = !{!8}
!air.version = !{!9}
!air.language_version = !{!10}
!air.compile_options = !{!11, !12}
!air.kernel = !{!13}

!0 = !{i32 1, !"wchar_size", i32 4}
!1 = !{i32 7, !"frame-pointer", i32 2}
!2 = !{i32 7, !"air.max_device_buffers", i32 31}
!3 = !{i32 7, !"air.max_constant_buffers", i32 31}
!4 = !{i32 7, !"air.max_threadgroup_buffers", i32 31}
!5 = !{i32 7, !"air.max_textures", i32 128}
!6 = !{i32 7, !"air.max_read_write_textures", i32 8}
!7 = !{i32 7, !"air.max_samplers", i32 16}
!8 = !{!"Apple metal version (metalfe)"}
!9 = !{i32 2, i32 8, i32 0}
!10 = !{!"Metal", i32 4, i32 0, i32 0}
!11 = !{!"air.compile.denorms_disable"}
!12 = !{!"air.compile.fast_math_enable"}
!13 = !{ptr @simdgroup_reduce, !14, !15}
!14 = !{}
!15 = !{!16, !17, !18, !19, !20, !21}
!16 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"src"}
!17 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"dst"}
!18 = !{i32 2, !"air.arg_type_name", !"uint", !"air.arg_name", !"count"}
!19 = !{i32 3, !"air.thread_position_in_threadgroup", !"air.arg_type_name", !"uint", !"air.arg_name", !"tid"}
!20 = !{i32 4, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"gid"}
!21 = !{i32 5, !"air.threadgroup_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"wg"}
