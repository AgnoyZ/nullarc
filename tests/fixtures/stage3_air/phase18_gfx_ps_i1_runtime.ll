; Hand-written synthetic AIR fragment shader: Phase 18 / Wave 18A-2 non-constant i1 load.
; A 1-bit load from ordinary memory cannot be a valid NIR memory access width; the front end must refuse it
; cleanly (fail closed) instead of emitting a 1-bit nir_load_global and trapping in ac_nir_lower_mem_access.
;
; SPDX-License-Identifier: MIT

target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f16:16:16-f32:32:32"
target triple = "air64-apple-macosx15.0.0"

@some_flag = internal addrspace(1) global i8 undef, align 1

define <4 x float> @phase18_gfx_ps_i1_runtime(<2 x float> %uv) {
entry:
  %v = load i1, ptr addrspace(1) @some_flag, align 1
  %r = select i1 %v, <4 x float> <float 2.500000e-01, float 5.000000e-01, float 7.500000e-01, float 1.000000e+00>, <4 x float> <float 7.500000e-01, float 5.000000e-01, float 2.500000e-01, float 1.000000e+00>
  ret <4 x float> %r
}

!air.fragment = !{!0}
!0 = !{ptr @phase18_gfx_ps_i1_runtime, !1, !2}
!1 = !{!3}
!2 = !{!4}
!3 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4", !"air.arg_name", !"color"}
!4 = !{i32 0, !"air.fragment_input", !"air.center", !"air.perspective", !"air.arg_type_name", !"float2", !"air.arg_name", !"uv"}
