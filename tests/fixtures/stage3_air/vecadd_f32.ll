; SPDX-License-Identifier: MIT
;
; Stage 3 Phase 6 fixture: the E2E MSL kernel vecadd_f32 shape (C[i] = A[i] + B[i]).
;
; Three device buffers at Metal binding indices 0, 1, 2 and one `uint` thread_position_in_grid built-in.
; This is the minimal buffer-only AIR shape the Phase 5C live path compiled to 120 B of Wave32 ISA with
; RSRC 202C0001/0000008C/00000030 and user_sgpr = 6.
;
; Hand-written MIT fixture; it contains no cached IR and no Apple identifiers.

target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64"
target triple = "air64_v28-apple-macosx26.7.0"

define void @vecadd_f32(ptr addrspace(1) noundef readonly %A, ptr addrspace(1) noundef readonly %B, ptr addrspace(1) noundef writeonly %C, i32 noundef %i) local_unnamed_addr #0 {
entry:
  %idx = zext i32 %i to i64
  %ap = getelementptr float, ptr addrspace(1) %A, i64 %idx
  %av = load float, ptr addrspace(1) %ap, align 4
  %bp = getelementptr float, ptr addrspace(1) %B, i64 %idx
  %bv = load float, ptr addrspace(1) %bp, align 4
  %sum = fadd float %av, %bv
  %cp = getelementptr float, ptr addrspace(1) %C, i64 %idx
  store float %sum, ptr addrspace(1) %cp, align 4
  ret void
}

attributes #0 = { mustprogress nounwind "frame-pointer"="all" "no-builtins" "no-trapping-math"="true" "stack-protector-buffer-size"="8" "unsafe-fp-math"="true" }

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
!8 = !{!"nullarc-stage3-phase6-fixture"}
!9 = !{i32 2, i32 8, i32 0}
!10 = !{!"Metal", i32 4, i32 0, i32 0}
!11 = !{!"air.compile.denorms_disable"}
!12 = !{!"air.compile.fast_math_enable"}
!13 = !{ptr @vecadd_f32, !14, !15}
!14 = !{}
!15 = !{!16, !17, !18, !19}
!16 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"float", !"air.arg_name", !"A"}
!17 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"float", !"air.arg_name", !"B"}
!18 = !{i32 2, !"air.buffer", !"air.location_index", i32 2, i32 1, !"air.write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"float", !"air.arg_name", !"C"}
!19 = !{i32 3, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"i"}
