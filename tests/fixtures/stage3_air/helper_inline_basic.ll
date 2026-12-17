; SPDX-License-Identifier: MIT
;
; Stage 3 Phase 4B fixture: module-internal helper inlining.
;
; Hand-written minimal synthetic module exercising:
;   * a single-level helper with two returns merged into one phi at the call continuation (%clamp_add);
;   * a two-level call chain (%store -> %scale3 -> %add);
;   * tail calls (tail call i32 @add, tail call void @store);
;   * pointer (addrspace 1), i64 and i32 parameters;
;   * an alloca inside a helper (independent scratch offset per expansion).
;
; Semantics, for tid < count:
;   v = tid > 50 ? 50 : tid + 7
;   n = v * 3 + 5
;   c = n > 1000 ? 1000 : n + 7
;   out[tid] = c

target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32"
target triple = "air64_v28-apple-macosx26.7.0"

define internal i32 @clamp_add(i32 %v, i32 %limit) {
entry:
  %over = icmp ugt i32 %v, %limit
  br i1 %over, label %big, label %small
big:
  ret i32 %limit
small:
  %plus = add i32 %v, 7
  ret i32 %plus
}

define internal i32 @add(i32 %y) {
entry:
  %z = add i32 %y, 5
  ret i32 %z
}

define internal i32 @scale3(i32 %x) {
entry:
  %a = mul i32 %x, 3
  %b = tail call i32 @add(i32 %a)
  ret i32 %b
}

define internal void @store_result(ptr addrspace(1) %base, i64 %idx, i32 %val) {
entry:
  %slot = alloca i32, align 4
  store i32 %val, ptr %slot, align 4
  %lv = load i32, ptr %slot, align 4
  %scaled = call i32 @scale3(i32 %lv)
  %clamped = call i32 @clamp_add(i32 %scaled, i32 1000)
  %p = getelementptr inbounds i32, ptr addrspace(1) %base, i64 %idx
  store i32 %clamped, ptr addrspace(1) %p, align 4
  ret void
}

define void @helper_inline_basic(ptr addrspace(1) %out, i32 %count, i32 %tid) {
entry:
  %in = icmp ult i32 %tid, %count
  br i1 %in, label %body, label %exit
body:
  %idx = zext i32 %tid to i64
  %v = call i32 @clamp_add(i32 %tid, i32 50)
  tail call void @store_result(ptr addrspace(1) %out, i64 %idx, i32 %v)
  br label %exit
exit:
  ret void
}

!air.kernel = !{!0}
!0 = !{ptr @helper_inline_basic, !1, !2}
!1 = !{!3, !4, !5}
!2 = !{}
!3 = !{i32 0, !"air.buffer", !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"out"}
!4 = !{i32 1, !"air.arg_type_name", !"uint", !"air.arg_name", !"count"}
!5 = !{i32 2, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"tid"}
