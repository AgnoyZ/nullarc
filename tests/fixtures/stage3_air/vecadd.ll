; SPDX-License-Identifier: MIT
;
; Stage 3 Phase 1 fixture: vecadd, in the exact shape Apple's Metal compiler emits for
; tools/native_compute_kernels/vecadd_u32.comp, so the AIR -> NIR -> ACO path and the SPIR-V -> RADV -> ACO path
; compile the same kernel.
;
; Provenance: the body, the argument list and the metadata key set are the ones the AIR text cache holds for a
; trivial buffer kernel (compare ~/Library/Caches/nvmtl/aircache/826595880bcd77a0...ll, source_filename
; "add_seven", which is the same `out[thread_position_in_grid] = f(i)` shape). It is written out here rather than
; copied so the fixture carries no Apple IR, and so the arithmetic is the reference kernel's.
;
;   C[tid] = A[tid] + B[tid]   for tid < count
;
; Argument metadata follows the AIR contract: air.buffer with air.address_space 1 for the three buffers, and
; air.thread_position_in_grid for the index. The index arrives as a system value, not as a push constant, which
; is what makes this kernel's AIR argument list differ from the SPIR-V path's three BDAs plus a scalar; the
; front end maps the three buffers to USER_DATA 0:5 in metadata order, exactly the layout
; nvmtl_pm4_build_bda_user_data() writes.

target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64_v28-apple-macosx26.7.0"

; Function Attrs: mustprogress nounwind
define void @vecadd(ptr addrspace(1) noundef readonly captures(none) "air-buffer-no-alias" %a, ptr addrspace(1) noundef readonly captures(none) "air-buffer-no-alias" %b, ptr addrspace(1) noundef writeonly captures(none) "air-buffer-no-alias" %c, i32 noundef %count, i32 noundef %tid) local_unnamed_addr #0 {
entry:
  %in = icmp ult i32 %tid, %count
  br i1 %in, label %body, label %exit
body:
  %idx = zext i32 %tid to i64
  %ap = getelementptr inbounds i32, ptr addrspace(1) %a, i64 %idx
  %av = load i32, ptr addrspace(1) %ap, align 4
  %bp = getelementptr inbounds i32, ptr addrspace(1) %b, i64 %idx
  %bv = load i32, ptr addrspace(1) %bp, align 4
  %sum = add i32 %av, %bv
  %cp = getelementptr inbounds i32, ptr addrspace(1) %c, i64 %idx
  store i32 %sum, ptr addrspace(1) %cp, align 4
  br label %exit
exit:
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
!8 = !{!"Apple metal version (metalfe)"}
!9 = !{i32 2, i32 8, i32 0}
!10 = !{!"Metal", i32 4, i32 0, i32 0}
!11 = !{!"air.compile.denorms_disable"}
!12 = !{!"air.compile.fast_math_enable"}
!13 = !{ptr @vecadd, !14, !15}
!14 = !{}
!15 = !{!16, !17, !18, !19, !20}
!16 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"a"}
!17 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"b"}
!18 = !{i32 2, !"air.buffer", !"air.location_index", i32 2, i32 1, !"air.write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"c"}
!19 = !{i32 3, !"air.arg_type_name", !"uint", !"air.arg_name", !"count"}
!20 = !{i32 4, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"tid"}
