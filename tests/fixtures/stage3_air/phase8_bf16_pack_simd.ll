; Hand-written synthetic AIR compute module: BF16 conversion, pack/unpack, and simd ballot (phase8_bf16_pack_simd.ll).
; Exercises bfloat literals (0xR...), air.convert BF16<->f32, air.pack.unorm4x8 / air.unpack.unorm4x8,
; air.simd_broadcast_first, and air.simd_ballot.
;
; SPDX-License-Identifier: MIT

target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f16:16:16-f32:32:32"
target triple = "air64-apple-macosx15.0.0"

declare <4 x float> @air.convert.f.v4f32.f.v4bf16(<4 x bfloat>)
declare <4 x bfloat> @air.convert.f.v4bf16.f.v4f32(<4 x float>)
declare i32 @air.pack.unorm4x8.v4f32(<4 x float>)
declare <4 x float> @air.unpack.unorm4x8.v4f32(i32)
declare float @air.simd_broadcast_first.f32(float)
declare i64 @air.simd_ballot.i64(i1)

define void @phase8_bf16_pack_simd(ptr addrspace(1) %in, ptr addrspace(1) %out, i32 %gid) {
entry:
  %idx = zext i32 %gid to i64
  %ip = getelementptr inbounds <4 x bfloat>, ptr addrspace(1) %in, i64 %idx
  %bf = load <4 x bfloat>, ptr addrspace(1) %ip, align 8
  %f4 = call <4 x float> @air.convert.f.v4f32.f.v4bf16(<4 x bfloat> %bf)
  %x0 = extractelement <4 x float> %f4, i64 0
  %b0 = call float @air.simd_broadcast_first.f32(float %x0)
  %pos = fcmp ogt float %b0, 0.000000e+00
  %mask = call i64 @air.simd_ballot.i64(i1 %pos)
  %m32 = trunc i64 %mask to i32
  %mf = uitofp i32 %m32 to float
  %s = fadd fast float %x0, %mf
  %f4b = insertelement <4 x float> %f4, float %s, i64 0
  %pk = call i32 @air.pack.unorm4x8.v4f32(<4 x float> %f4b)
  %up = call <4 x float> @air.unpack.unorm4x8.v4f32(i32 %pk)
  %bf_out = call <4 x bfloat> @air.convert.f.v4bf16.f.v4f32(<4 x float> %up)
  %b_one = fadd bfloat 0xR3F80, 0xR3F80
  %bf_fin = insertelement <4 x bfloat> %bf_out, bfloat %b_one, i64 3
  %op = getelementptr inbounds <4 x bfloat>, ptr addrspace(1) %out, i64 %idx
  store <4 x bfloat> %bf_fin, ptr addrspace(1) %op, align 8
  ret void
}

!air.kernel = !{!0}
!0 = !{ptr @phase8_bf16_pack_simd, !1, !2}
!1 = !{}
!2 = !{!3, !4, !5}
!3 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 8, !"air.arg_type_name", !"bfloat4", !"air.arg_name", !"in"}
!4 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.write", !"air.address_space", i32 1, !"air.arg_type_size", i32 8, !"air.arg_type_name", !"bfloat4", !"air.arg_name", !"out"}
!5 = !{i32 2, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"gid"}
