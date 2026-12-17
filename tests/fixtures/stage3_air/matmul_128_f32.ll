; SPDX-License-Identifier: MIT
;
; Stage 3 Phase 6 fixture: the E2E MSL kernel matmul_128_f32 shape.
;
; C = A * B for 128 x 128 f32 matrices using 16 x 16 threadgroups, two 16 x 16 threadgroup tiles (1024 B
; each), two workgroup barriers per tile, and three uint2 built-ins:
;   gid = thread_position_in_grid, tid = thread_position_in_threadgroup, grp = threadgroup_position_in_grid.
;
; The blocks are deliberately printed in the order a real optimizing backend produces: the exit block appears
; right after entry and reads %add32, which is defined in the inner-loop header printed later in the text.
; That block order is valid LLVM IR -- the inner header dominates the exit -- but a one-pass emitter that
; binds an SSA value only when its defining instruction is emitted reports "unknown value '%add32'" unless it
; orders blocks by SSA dependency. This is the exact construct that made the Phase 5C AIR compile of
; matmul_128_f32 fall back to the Native Set-0 path. The fixture pins it together with the 2-D built-ins,
; threadgroup memory, barriers, extractelement, and the nested loop/phi shape.
;
; Hand-written MIT fixture; it contains no cached IR and no Apple identifiers.

target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64"
target triple = "air64_v28-apple-macosx26.7.0"

define void @matmul_128_f32(ptr addrspace(1) noundef readonly %A, ptr addrspace(1) noundef readonly %B, ptr addrspace(1) noundef writeonly %C, ptr addrspace(3) %As, ptr addrspace(3) %Bs, <2 x i32> noundef %gid, <2 x i32> noundef %tid, <2 x i32> noundef %grp) local_unnamed_addr #0 {
entry:
  %gidx = extractelement <2 x i32> %gid, i64 0
  %gidy = extractelement <2 x i32> %gid, i64 1
  %lx = extractelement <2 x i32> %tid, i64 0
  %ly = extractelement <2 x i32> %tid, i64 1
  %grpx = extractelement <2 x i32> %grp, i64 0
  %grpy = extractelement <2 x i32> %grp, i64 1
  %row = shl i32 %grpy, 4
  %col = shl i32 %grpx, 4
  %ly16 = shl i32 %ly, 4
  %lxoff = add i32 %ly16, %lx
  %lxoff64 = zext i32 %lxoff to i64
  %as_tile = getelementptr float, ptr addrspace(3) %As, i64 %lxoff64
  %bs_tile = getelementptr float, ptr addrspace(3) %Bs, i64 %lxoff64
  %rowly = add i32 %row, %ly
  %rowbase = mul i32 %rowly, 128
  %colx = add i32 %col, %lx
  %gidy128 = shl i32 %gidy, 7
  %outidx = add i32 %gidy128, %gidx
  %outidx64 = zext i32 %outidx to i64
  %outptr = getelementptr float, ptr addrspace(1) %C, i64 %outidx64
  br label %outer.body
exit:
  store float %add32, ptr addrspace(1) %outptr, align 4
  ret void
outer.body:
  %k0 = phi i32 [ 0, %entry ], [ %k0.next, %outer.latch ]
  %acc0 = phi float [ 0.000000e+00, %entry ], [ %add32, %outer.latch ]
  %rowk = add i32 %rowbase, %k0
  %rowk_x = add i32 %rowk, %lx
  %rowk_x64 = zext i32 %rowk_x to i64
  %ap = getelementptr float, ptr addrspace(1) %A, i64 %rowk_x64
  %av = load float, ptr addrspace(1) %ap, align 4
  store float %av, ptr addrspace(3) %as_tile, align 4
  %k0ly = add i32 %k0, %ly
  %bk = mul i32 %k0ly, 128
  %bk_x = add i32 %bk, %colx
  %bk_x64 = zext i32 %bk_x to i64
  %bp = getelementptr float, ptr addrspace(1) %B, i64 %bk_x64
  %bv = load float, ptr addrspace(1) %bp, align 4
  store float %bv, ptr addrspace(3) %bs_tile, align 4
  call void @air.wg.barrier(i32 2, i32 1)
  br label %inner.header
inner.header:
  %k = phi i32 [ 0, %outer.body ], [ %k.next, %inner.header ]
  %acc = phi float [ %acc0, %outer.body ], [ %add32, %inner.header ]
  %asidx = add i32 %ly16, %k
  %asidx64 = zext i32 %asidx to i64
  %asp = getelementptr float, ptr addrspace(3) %As, i64 %asidx64
  %asv = load float, ptr addrspace(3) %asp, align 4
  %bsidx = shl i32 %k, 4
  %bsidx2 = add i32 %bsidx, %lx
  %bsidx64 = zext i32 %bsidx2 to i64
  %bsp = getelementptr float, ptr addrspace(3) %Bs, i64 %bsidx64
  %bsv = load float, ptr addrspace(3) %bsp, align 4
  %prod = fmul float %asv, %bsv
  %add32 = fadd float %acc, %prod
  %k.next = add i32 %k, 1
  %cmp1 = icmp ult i32 %k, 15
  br i1 %cmp1, label %inner.header, label %outer.latch
outer.latch:
  call void @air.wg.barrier(i32 2, i32 1)
  %k0.next = add i32 %k0, 16
  %done = icmp eq i32 %k0.next, 128
  br i1 %done, label %exit, label %outer.body
}

declare void @air.wg.barrier(i32, i32) local_unnamed_addr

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
!13 = !{ptr @matmul_128_f32, !14, !15}
!14 = !{}
!15 = !{!16, !17, !18, !19, !20, !21, !22, !23}
!16 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"float", !"air.arg_name", !"A"}
!17 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"float", !"air.arg_name", !"B"}
!18 = !{i32 2, !"air.buffer", !"air.location_index", i32 2, i32 1, !"air.write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"float", !"air.arg_name", !"C"}
!19 = !{i32 3, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 3, !"air.arg_type_size", i32 1024, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"float", !"air.arg_name", !"As"}
!20 = !{i32 4, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read_write", !"air.address_space", i32 3, !"air.arg_type_size", i32 1024, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"float", !"air.arg_name", !"Bs"}
!21 = !{i32 5, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint2", !"air.arg_name", !"gid"}
!22 = !{i32 6, !"air.thread_position_in_threadgroup", !"air.arg_type_name", !"uint2", !"air.arg_name", !"tid"}
!23 = !{i32 7, !"air.threadgroup_position_in_grid", !"air.arg_type_name", !"uint2", !"air.arg_name", !"grp"}
