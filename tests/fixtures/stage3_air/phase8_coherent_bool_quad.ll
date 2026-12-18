; Hand-written synthetic AIR compute module: coherent device I/O, quad rotate, and boolean casts (phase8_coherent_bool_quad.ll).
; Exercises air.load.device_coherent, air.store.device_coherent, air.quad_shuffle_rotate_down,
; llvm.ctpop.i32, llvm.fshl.i32, and 1-bit boolean sext/zext (which previously triggered ACO p_extract asserts).
;
; SPDX-License-Identifier: MIT

target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f16:16:16-f32:32:32"
target triple = "air64-apple-macosx15.0.0"

declare i32 @air.load.device_coherent.i32.p1i32(ptr addrspace(1))
declare void @air.store.device_coherent.i32.p1i32(i32, ptr addrspace(1))
declare i32 @air.quad_shuffle_rotate_down.i32(i32, i16)
declare i32 @llvm.ctpop.i32(i32)
declare i32 @llvm.fshl.i32(i32, i32, i32)

define void @phase8_coherent_bool_quad(ptr addrspace(1) %in, ptr addrspace(1) %out, i32 %gid) {
entry:
  %idx = zext i32 %gid to i64
  %ip = getelementptr inbounds i32, ptr addrspace(1) %in, i64 %idx
  %v = call i32 @air.load.device_coherent.i32.p1i32(ptr addrspace(1) %ip)
  %pop = call i32 @llvm.ctpop.i32(i32 %v)
  %rot = call i32 @llvm.fshl.i32(i32 %v, i32 %pop, i32 3)
  %q = call i32 @air.quad_shuffle_rotate_down.i32(i32 %rot, i16 1)
  %gt = icmp sgt i32 %q, 0
  %se = sext i1 %gt to i32
  %ze = zext i1 %gt to i32
  %res = xor i32 %q, %se
  %fin = add i32 %res, %ze
  %op = getelementptr inbounds i32, ptr addrspace(1) %out, i64 %idx
  call void @air.store.device_coherent.i32.p1i32(i32 %fin, ptr addrspace(1) %op)
  ret void
}

!air.kernel = !{!0}
!0 = !{ptr @phase8_coherent_bool_quad, !1, !2}
!1 = !{}
!2 = !{!3, !4, !5}
!3 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"in"}
!4 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"out"}
!5 = !{i32 2, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"gid"}
