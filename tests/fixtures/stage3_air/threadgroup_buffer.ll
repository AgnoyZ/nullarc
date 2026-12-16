; SPDX-License-Identifier: MIT
;
; Stage 3 Phase 3 fixture: a threadgroup (addrspace 3) buffer argument.
;
; This is the shape that made the front end crash in Phase 2/early Phase 3. A threadgroup buffer is not a buffer
; device address: its base is offset 0 of this workgroup's LDS allocation, so the front end models it as a 32-bit
; LDS offset (nir_load_shared / nir_store_shared take exactly that). Treating it as a two-word BDA -- which is what
; classifying it as an ordinary AIR_ARG_BUFFER did -- produced a 64-bit value where LDS addressing expects 32, and
; the first `getelementptr ..., i64 %idx` through it asserted inside nir_builder (nir_builder.c:98).
;
; The fixture also covers the second half of that bug: the metadata's `air.address_space` is `i32 3`, and the
; argument parser must read the *value* 3 and not the `3` inside the `i32` type token.

target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64"
target triple = "air64_v28-apple-macosx26.7.0"

define void @threadgroup_buffer(ptr addrspace(3) noundef %tg, ptr addrspace(1) noundef readonly %in, ptr addrspace(1) noundef writeonly %out, i32 noundef %tid) local_unnamed_addr {
entry:
  %idx = zext i32 %tid to i64
  %sp = getelementptr inbounds i32, ptr addrspace(3) %tg, i64 %idx
  %vp = getelementptr inbounds i32, ptr addrspace(1) %in, i64 %idx
  %v = load i32, ptr addrspace(1) %vp, align 4
  store i32 %v, ptr addrspace(3) %sp, align 4
  ; Read it back through LDS and write it out, so the store cannot be dead-code eliminated.
  %r = load i32, ptr addrspace(3) %sp, align 4
  %op = getelementptr inbounds i32, ptr addrspace(1) %out, i64 %idx
  store i32 %r, ptr addrspace(1) %op, align 4
  ret void
}

!air.kernel = !{!0}
!0 = !{ptr @threadgroup_buffer, !1, !2}
!1 = !{}
!2 = !{!3, !4, !5, !6}
!3 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 3, !"air.arg_type_size", i32 256, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"uint", !"air.arg_name", !"tg"}
!4 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"in"}
!5 = !{i32 2, !"air.buffer", !"air.location_index", i32 2, i32 1, !"air.write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"out"}
!6 = !{i32 3, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"tid"}
