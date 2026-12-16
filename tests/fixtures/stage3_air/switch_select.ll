; SPDX-License-Identifier: MIT
;
; Stage 3 Phase 3 fixture: a four-way `switch` over an integer selector.
;
; LLVM's `switch` is a multi-way branch, and it is the terminator whose case list spans several lines. The front
; end lowers it to a chain of conditional branches in fresh blocks (see emit_terminator in air_nir_frontend.c),
; which is what nir_lower_goto_ifs() already structurizes. This fixture exists to prove three things a hand-written
; case cannot:
;
;   * the case list's non-instruction lines are folded into the terminator rather than fed to emit_instr();
;   * each case target keeps exactly one predecessor, so no phi changes shape;
;   * the default arm is reachable and is the fall-through of the last test.
;
;   out[tid] = pick(A[tid])   where pick is 0->+1, 1->+2, 2->+3, anything else->+100

target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64"
target triple = "air64_v28-apple-macosx26.7.0"

define void @switch_select(ptr addrspace(1) noundef readonly %in, ptr addrspace(1) noundef writeonly %out, i32 noundef %tid) local_unnamed_addr {
entry:
  %idx = zext i32 %tid to i64
  %p = getelementptr inbounds i32, ptr addrspace(1) %in, i64 %idx
  %sel = load i32, ptr addrspace(1) %p, align 4
  switch i32 %sel, label %default [
    i32 0, label %case0
    i32 1, label %case1
    i32 2, label %case2
  ]

case0:
  %r0 = add i32 %sel, 1
  br label %join

case1:
  %r1 = add i32 %sel, 2
  br label %join

case2:
  %r2 = add i32 %sel, 3
  br label %join

default:
  %rd = add i32 %sel, 100
  br label %join

join:
  %result = phi i32 [ %r0, %case0 ], [ %r1, %case1 ], [ %r2, %case2 ], [ %rd, %default ]
  %q = getelementptr inbounds i32, ptr addrspace(1) %out, i64 %idx
  store i32 %result, ptr addrspace(1) %q, align 4
  ret void
}

!air.kernel = !{!0}
!0 = !{ptr @switch_select, !1, !2}
!1 = !{}
!2 = !{!3, !4, !5}
!3 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"in"}
!4 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"out"}
!5 = !{i32 2, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"tid"}
