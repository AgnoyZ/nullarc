; Hand-written synthetic AIR post-tessellation vertex shader (Phase 17, overflow argument-table layout).
; Seven buffer arguments plus the 1-word air.patch_id and 2-word air.position_in_patch exceed the 16-word
; direct USER_DATA packet, so the shader uses the 8-byte-aligned argument table. The patch slots must be laid
; out at their exact byte offsets (patch_id: 4 bytes; position_in_patch: 8 bytes) in metadata order.
;
; SPDX-License-Identifier: MIT

target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f16:16:16-f32:32:32"
target triple = "air64-apple-macosx15.0.0"

define <{ <4 x float>, <2 x float> }> @phase17_patch_vs_argtable(ptr addrspace(1) readonly captures(none) "air-buffer-no-alias" %params, ptr addrspace(1) readonly captures(none) "air-buffer-no-alias" %weights, ptr addrspace(1) readnone captures(none) "air-buffer-no-alias" %b2, ptr addrspace(1) readnone captures(none) "air-buffer-no-alias" %b3, ptr addrspace(1) readnone captures(none) "air-buffer-no-alias" %b4, ptr addrspace(1) readnone captures(none) "air-buffer-no-alias" %b5, ptr addrspace(1) readnone captures(none) "air-buffer-no-alias" %b6, <2 x float> %patchCoord, i32 %patchID) {
entry:
  %px = extractelement <2 x float> %patchCoord, i64 0
  %py = extractelement <2 x float> %patchCoord, i64 1
  %pid = zext i32 %patchID to i64
  %pp = getelementptr inbounds float, ptr addrspace(1) %params, i64 %pid
  %pv = load float, ptr addrspace(1) %pp, align 4
  %wp = getelementptr inbounds float, ptr addrspace(1) %weights, i64 %pid
  %wv = load float, ptr addrspace(1) %wp, align 4
  %sx = fadd float %px, %pv
  %sy = fadd float %py, %wv
  %p0 = insertelement <4 x float> undef, float %sx, i64 0
  %p1 = insertelement <4 x float> %p0, float %sy, i64 1
  %p2 = insertelement <4 x float> %p1, float 0.000000e+00, i64 2
  %pos = insertelement <4 x float> %p2, float 1.000000e+00, i64 3
  %u0 = insertelement <2 x float> undef, float %px, i64 0
  %uv = insertelement <2 x float> %u0, float %py, i64 1
  %r0 = insertvalue <{ <4 x float>, <2 x float> }> undef, <4 x float> %pos, 0
  %r1 = insertvalue <{ <4 x float>, <2 x float> }> %r0, <2 x float> %uv, 1
  ret <{ <4 x float>, <2 x float> }> %r1
}

!air.vertex = !{!0}
!0 = !{ptr @phase17_patch_vs_argtable, !1, !2, !10}
!1 = !{!3, !4}
!2 = !{!5, !6, !7, !8, !9, !11, !12, !13, !14}
!3 = !{!"air.position", !"air.arg_type_name", !"float4", !"air.arg_name", !"position"}
!4 = !{!"air.vertex_output", !"generated(9texcoord0Dv2_f)", !"air.arg_type_name", !"float2", !"air.arg_name", !"uv"}
!5 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"float", !"air.arg_name", !"params"}
!6 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"float", !"air.arg_name", !"weights"}
!7 = !{i32 2, !"air.buffer", !"air.location_index", i32 2, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"float", !"air.arg_name", !"b2"}
!8 = !{i32 3, !"air.buffer", !"air.location_index", i32 3, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"float", !"air.arg_name", !"b3"}
!9 = !{i32 4, !"air.buffer", !"air.location_index", i32 4, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"float", !"air.arg_name", !"b4"}
!11 = !{i32 5, !"air.buffer", !"air.location_index", i32 5, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"float", !"air.arg_name", !"b5"}
!12 = !{i32 6, !"air.buffer", !"air.location_index", i32 6, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"float", !"air.arg_name", !"b6"}
!13 = !{i32 7, !"air.position_in_patch", !"air.arg_type_name", !"float2", !"air.arg_name", !"patchCoord"}
!14 = !{i32 8, !"air.patch_id", !"air.arg_type_name", !"uint", !"air.arg_name", !"patchID"}
!10 = !{!"air.patch", !"quad", !"air.patch_control_point", i32 16}
