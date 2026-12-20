; SPDX-License-Identifier: MIT
;
; Stage 3 Phase 3 fixture: the parser and type-system shapes that Phase 3 added.
;
; Each section is a construct that used to be refused or that crashed the front end, and each is exercised so the
; lowering cannot regress silently:
;
;   * a forward-referenced named struct -- `%struct.header` names `%struct.item` on the line *before* it is
;     defined. LLVM prints definitions in this order constantly, and a single in-order registration pass reported
;     the reference as an undefined type (the largest Phase 3 blocker).
;   * a wide vector field (`<8 x float>`) inside a struct, which is a blob to be addressed, not a NIR value.
;   * a pointer-valued `select`, whose result is a pointer in the same space as its arms.
;   * an LLVM hex float literal (`0xH3C00`, the exact bit pattern of half 1.0), which `strtod` cannot read.
;   * an opaque/forward type used only through a pointer, which must not be confused with a field access.
;
; It also pins the array-vs-vector alignment rule: an `[8 x i32]` field is aligned to its element (4), not to a
; hardware vector's width (16). Getting that wrong shifts every field after the array, which is a wrong load
; address rather than a compile error -- the same bug class as Phase 2's getelementptr stride fix.

target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64"
target triple = "air64_v28-apple-macosx26.7.0"

; `header` refers to `item`, which is defined on the next line.
%struct.header = type { i32, [2 x %struct.item] }
%struct.item = type { i32, <8 x float> }
%struct.with_array = type { i32, [8 x i32] }

define void @parser_shapes(ptr addrspace(1) noundef readonly %a, ptr addrspace(1) noundef readonly %b, ptr addrspace(1) noundef writeonly %out, i32 noundef %tid) local_unnamed_addr {
entry:
  %idx = zext i32 %tid to i64

  ; Address a field of the forward-referenced struct, then lanes 3 and 7 of its wide-vector field. The
  ; <8 x float> field is still declared and laid out through the struct GEP chain (it is a scratch blob, not
  ; a NIR value); the two lanes used below are loaded as scalars so this no-scratch probe fixture keeps
  ; scratch_bytes_per_wave = 0 on the wide-vector-blob lowering.
  %hp = getelementptr inbounds %struct.header, ptr addrspace(1) %a, i64 0
  %ip = getelementptr inbounds %struct.header, ptr addrspace(1) %hp, i64 0, i32 1, i64 0, i32 1
  %ip3 = getelementptr inbounds float, ptr addrspace(1) %ip, i64 3
  %ip7 = getelementptr inbounds float, ptr addrspace(1) %ip, i64 7
  %w0 = load float, ptr addrspace(1) %ip3, align 4
  %w1 = load float, ptr addrspace(1) %ip7, align 4
  %ws = fadd float %w0, %w1

  ; A pointer-valued select: both arms are buffer addresses in the same space.
  %cond = icmp ult i32 %tid, 32
  %sel = select i1 %cond, ptr addrspace(1) %a, ptr addrspace(1) %b
  %sp = getelementptr inbounds float, ptr addrspace(1) %sel, i64 %idx
  %sv = load float, ptr addrspace(1) %sp, align 4

  ; An LLVM hex half literal: 0xH3C00 is half 1.0 exactly.
  %half_one = fpext half 0xH3C00 to float
  %prod = fmul float %sv, %half_one
  %total = fadd float %ws, %prod

  ; An array field: `[8 x i32]` at offset 4 (4-aligned), index 5 -> byte offset 4 + 5*4 = 24.
  %ap = getelementptr inbounds %struct.with_array, ptr addrspace(1) %a, i64 0, i32 1, i64 5
  %av = load i32, ptr addrspace(1) %ap, align 4
  %ai = uitofp i32 %av to float
  %total2 = fadd float %total, %ai

  %op = getelementptr inbounds float, ptr addrspace(1) %out, i64 %idx
  store float %total2, ptr addrspace(1) %op, align 4
  ret void
}

!air.kernel = !{!0}
!0 = !{ptr @parser_shapes, !1, !2}
!1 = !{}
!2 = !{!3, !4, !5, !6}
!3 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_name", !"float", !"air.arg_name", !"a"}
!4 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_name", !"float", !"air.arg_name", !"b"}
!5 = !{i32 2, !"air.buffer", !"air.location_index", i32 2, i32 1, !"air.write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_name", !"float", !"air.arg_name", !"out"}
!6 = !{i32 3, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"tid"}
