; Hand-written synthetic AIR compute kernel: Phase 14 argument-buffer / bindless descriptor metadata.
; The first kernel argument is an air.indirect_buffer struct in address space 2 containing scalar
; constant data plus texture, sampler, buffer and nested argument-buffer descriptor fields. The body
; only reads the leading float field through ordinary global buffer loads; the descriptor fields are
; recorded in metadata so the offline frontend emits deterministic metadata counts while the runtime
; loader stays fail-closed before dlopen.
;
; SPDX-License-Identifier: MIT

target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f16:16:16-f32:32:32"
target triple = "air64-apple-macosx15.0.0"

%struct.texture2d_wrapper = type { i64 }
%struct.sampler_wrapper = type { i64 }
%struct.argbuf_t = type { float, %struct.texture2d_wrapper, %struct.sampler_wrapper, i64, i64 }

define void @phase14_argbuf_bindless(ptr addrspace(2) %ab, ptr addrspace(1) %out, i32 %tid) {
entry:
  %scale = load float, ptr addrspace(2) %ab, align 4
  %idx = zext i32 %tid to i64
  %op = getelementptr inbounds float, ptr addrspace(1) %out, i64 %idx
  store float %scale, ptr addrspace(1) %op, align 4
  ret void
}

!air.kernel = !{!0}
!0 = !{ptr @phase14_argbuf_bindless, !1, !2}
!1 = !{}
!2 = !{!3, !4, !5}
!3 = !{i32 0, !"air.indirect_buffer", !"air.buffer_size", i32 88, !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 2, !"air.struct_type_info", !6, !"air.arg_type_size", i32 88, !"air.arg_type_align_size", i32 8, !"air.arg_type_name", !"argbuf_t", !"air.arg_name", !"ab"}
!4 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"float", !"air.arg_name", !"out"}
!5 = !{i32 2, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"tid"}
!6 = !{i32 0, !"air.indirect_argument", !7, i32 8, !"air.indirect_argument", !8, i32 16, !"air.indirect_argument", !9, i32 24, !"air.indirect_argument", !10, i32 32, !"air.indirect_argument", !11}
!7 = !{i32 0, !"air.indirect_constant", !"air.arg_type_name", !"float", !"air.arg_name", !"scale"}
!8 = !{i32 4, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.sample", !"air.arg_type_name", !"texture2d<float, sample>", !"air.arg_name", !"tex"}
!9 = !{i32 5, !"air.sampler", !"air.location_index", i32 1, i32 1, !"air.arg_type_name", !"sampler", !"air.arg_name", !"samp"}
!10 = !{i32 6, !"air.buffer", !"air.location_index", i32 2, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_name", !"float", !"air.arg_name", !"data"}
!11 = !{i32 7, !"air.indirect_buffer", !"air.address_space", i32 2, !"air.arg_type_name", !"argbuf_t", !"air.arg_name", !"nested"}
