; Item 35 synthetic AIR regression fixture (original, licence-clean).
; Reproduces the per-lane imageblock cell shape that WindowServer's
; variable_blur_copy_base_mip kernel uses, without Apple's IR:
; each thread assembles a 2x2 group of cells as 2*tid, (2*tid)|1 and an
; insertelement, and reads it back through air.imageblock_data.
; Every cell receives its thread-linear index*4 + k, so any cell pair the
; translator linearises onto one slot shows up as a duplicate value.
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64_v28-apple-macosx26.7.0"

%"struct.metal::_imageblock_base" = type { ptr addrspace(4) }

define void @item35_imageblock_lane2x2(%"struct.metal::_imageblock_base" %0, <2 x i16> noundef %1, <2 x i16> noundef %2, ptr addrspace(1) %3) {
entry:
  %4 = extractelement <2 x i16> %1, i64 0
  %5 = extractelement <2 x i16> %1, i64 1
  %6 = shl <2 x i16> %1, splat (i16 1)
  %7 = extractelement <2 x i16> %6, i64 0
  %8 = or i16 %7, 1
  %9 = extractelement <2 x i16> %6, i64 1
  %10 = or i16 %9, 1
  %11 = insertelement <2 x i16> %6, i16 %8, i64 0
  %12 = insertelement <2 x i16> %6, i16 %10, i64 1
  %13 = insertelement <2 x i16> %11, i16 %10, i64 1
  %14 = mul i16 %5, 18
  %15 = add i16 %14, %4
  %16 = zext i16 %15 to i64
  %17 = shl i64 %16, 2
  %18 = add i64 %17, 0
  %19 = add i64 %17, 1
  %20 = add i64 %17, 2
  %21 = add i64 %17, 3
  %22 = tail call ptr addrspace(4) @air.imageblock_data(<2 x i16> %6, i32 0, i16 0)
  store i64 %18, ptr addrspace(4) %22, align 8
  %23 = tail call ptr addrspace(4) @air.imageblock_data(<2 x i16> %11, i32 0, i16 0)
  store i64 %19, ptr addrspace(4) %23, align 8
  %24 = tail call ptr addrspace(4) @air.imageblock_data(<2 x i16> %12, i32 0, i16 0)
  store i64 %20, ptr addrspace(4) %24, align 8
  %25 = tail call ptr addrspace(4) @air.imageblock_data(<2 x i16> %13, i32 0, i16 0)
  store i64 %21, ptr addrspace(4) %25, align 8
  tail call void @air.wg.barrier(i32 8, i32 1)
  %26 = tail call ptr addrspace(4) @air.imageblock_data(<2 x i16> %6, i32 0, i16 0)
  %27 = load i64, ptr addrspace(4) %26, align 8
  %28 = getelementptr inbounds i64, ptr addrspace(1) %3, i64 %17
  store i64 %27, ptr addrspace(1) %28, align 8
  %29 = tail call ptr addrspace(4) @air.imageblock_data(<2 x i16> %11, i32 0, i16 0)
  %30 = load i64, ptr addrspace(4) %29, align 8
  %31 = add i64 %17, 1
  %32 = getelementptr inbounds i64, ptr addrspace(1) %3, i64 %31
  store i64 %30, ptr addrspace(1) %32, align 8
  %33 = tail call ptr addrspace(4) @air.imageblock_data(<2 x i16> %12, i32 0, i16 0)
  %34 = load i64, ptr addrspace(4) %33, align 8
  %35 = add i64 %17, 2
  %36 = getelementptr inbounds i64, ptr addrspace(1) %3, i64 %35
  store i64 %34, ptr addrspace(1) %36, align 8
  %37 = tail call ptr addrspace(4) @air.imageblock_data(<2 x i16> %13, i32 0, i16 0)
  %38 = load i64, ptr addrspace(4) %37, align 8
  %39 = add i64 %17, 3
  %40 = getelementptr inbounds i64, ptr addrspace(1) %3, i64 %39
  store i64 %38, ptr addrspace(1) %40, align 8
  ret void
}

declare ptr addrspace(4) @air.imageblock_data(<2 x i16>, i32, i16) local_unnamed_addr
declare void @air.wg.barrier(i32, i32) local_unnamed_addr

!air.kernel = !{!0}
!0 = !{ptr @item35_imageblock_lane2x2, !1, !2}
!1 = !{}
!2 = !{!3, !4, !5, !6}
!3 = !{i32 0, !"air.imageblock", !"explicit", !"air.imageblock_data_size", i32 8, !"air.struct_type_info", !7, !"air.arg_type_align_size", i32 8, !"air.arg_type_name", !"imageblock<Item35Cell, layout_explicit>", !"air.arg_name", !"blk"}
!4 = !{i32 1, !"air.thread_position_in_threadgroup", !"air.arg_type_name", !"ushort2", !"air.arg_name", !"tid"}
!5 = !{i32 2, !"air.threads_per_threadgroup", !"air.arg_type_name", !"ushort2", !"air.arg_name", !"tpt"}
!6 = !{i32 3, !"air.buffer", !"air.buffer_size", i32 8, !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 8, !"air.arg_type_align_size", i32 8, !"air.arg_type_name", !"ulong", !"air.arg_name", !"out"}
!7 = !{i32 0, i32 8, i32 0, !"ulong", !"v"}
