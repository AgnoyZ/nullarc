; Hand-written synthetic AIR compute module: global atomic histogram (atomic_hist_u32).
; Exercises air.atomic.global.fetch_add, air.atomic.global.load, and air.atomic.global.store on addrspace(1).
;
; SPDX-License-Identifier: MIT

target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f16:16:16-f32:32:32"
target triple = "air64-apple-macosx15.0.0"

declare i32 @air.atomic.global.fetch_add.u.i32(ptr addrspace(1), i32, i32, i32, i1)
declare i32 @air.atomic.global.load.i32(ptr addrspace(1), i32, i32, i1)
declare void @air.atomic.global.store.i32(ptr addrspace(1), i32, i32, i32, i1)

define void @atomic_hist_u32(ptr addrspace(1) %bins, ptr addrspace(1) %hist, ptr addrspace(1) %snap, i32 %gid) {
entry:
  %idx64 = zext i32 %gid to i64
  %bp = getelementptr inbounds i32, ptr addrspace(1) %bins, i64 %idx64
  %b = load i32, ptr addrspace(1) %bp, align 4
  %bm = and i32 %b, 15
  %bm64 = zext i32 %bm to i64
  %hp = getelementptr inbounds i32, ptr addrspace(1) %hist, i64 %bm64
  %old = call i32 @air.atomic.global.fetch_add.u.i32(ptr addrspace(1) %hp, i32 1, i32 0, i32 1, i1 true)
  %cur = call i32 @air.atomic.global.load.i32(ptr addrspace(1) %hp, i32 0, i32 1, i1 true)
  %sum = add i32 %old, %cur
  %sp = getelementptr inbounds i32, ptr addrspace(1) %snap, i64 %idx64
  call void @air.atomic.global.store.i32(ptr addrspace(1) %sp, i32 %sum, i32 0, i32 1, i1 true)
  ret void
}

!air.kernel = !{!0}
!0 = !{ptr @atomic_hist_u32, !1, !2}
!1 = !{}
!2 = !{!3, !4, !5, !6}
!3 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"bins"}
!4 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"hist"}
!5 = !{i32 2, !"air.buffer", !"air.location_index", i32 2, i32 1, !"air.write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"snap"}
!6 = !{i32 3, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"gid"}
