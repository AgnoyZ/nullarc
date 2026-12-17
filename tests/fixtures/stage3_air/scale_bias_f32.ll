; SPDX-License-Identifier: MIT
;
; Stage 3 Phase 6 fixture: the E2E MSL kernel scale_bias_f32 shape (Y[i] = X[i] * 2.5 + 1.25).
;
; Two device buffers at Metal binding indices 0 and 1 and one `uint` thread_position_in_grid built-in.
; The Phase 5C live path compiled this shape to 96 B of Wave32 ISA with RSRC 202C0001/00000088/00000030
; and user_sgpr = 4.
;
; Hand-written MIT fixture; it contains no cached IR and no Apple identifiers.

target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64"
target triple = "air64_v28-apple-macosx26.7.0"

define void @scale_bias_f32(ptr addrspace(1) noundef readonly %X, ptr addrspace(1) noundef writeonly %Y, i32 noundef %i) local_unnamed_addr #0 {
entry:
  %idx = zext i32 %i to i64
  %xp = getelementptr float, ptr addrspace(1) %X, i64 %idx
  %xv = load float, ptr addrspace(1) %xp, align 4
  %scaled = fmul float %xv, 2.500000e+00
  %biased = fadd float %scaled, 1.250000e+00
  %yp = getelementptr float, ptr addrspace(1) %Y, i64 %idx
  store float %biased, ptr addrspace(1) %yp, align 4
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
!13 = !{ptr @scale_bias_f32, !14, !15}
!14 = !{}
!15 = !{!16, !17, !18}
!16 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"float", !"air.arg_name", !"X"}
!17 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"float", !"air.arg_name", !"Y"}
!18 = !{i32 2, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"i"}
