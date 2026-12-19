; Hand-written synthetic AIR fragment shader: Phase 12 20 perspective-interpolated scalar
; fragment_input varyings summed into MRT0, exercising the expanded 32-entry SPI_PS_INPUT_CNTL table.
;
; SPDX-License-Identifier: MIT

target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f16:16:16-f32:32:32"
target triple = "air64-apple-macosx15.0.0"

define <4 x float> @phase12_gfx_ps_many_inputs(float %v0, float %v1, float %v2, float %v3, float %v4, float %v5, float %v6, float %v7, float %v8, float %v9, float %v10, float %v11, float %v12, float %v13, float %v14, float %v15, float %v16, float %v17, float %v18, float %v19) {
entry:
  %s0 = fadd fast float %v0, %v1
  %s1 = fadd fast float %s0, %v2
  %s2 = fadd fast float %s1, %v3
  %s3 = fadd fast float %s2, %v4
  %s4 = fadd fast float %s3, %v5
  %s5 = fadd fast float %s4, %v6
  %s6 = fadd fast float %s5, %v7
  %s7 = fadd fast float %s6, %v8
  %s8 = fadd fast float %s7, %v9
  %s9 = fadd fast float %s8, %v10
  %s10 = fadd fast float %s9, %v11
  %s11 = fadd fast float %s10, %v12
  %s12 = fadd fast float %s11, %v13
  %s13 = fadd fast float %s12, %v14
  %s14 = fadd fast float %s13, %v15
  %s15 = fadd fast float %s14, %v16
  %s16 = fadd fast float %s15, %v17
  %s17 = fadd fast float %s16, %v18
  %sum = fadd fast float %s17, %v19
  %o0 = insertelement <4 x float> undef, float %sum, i64 0
  %o1 = insertelement <4 x float> %o0, float %sum, i64 1
  %o2 = insertelement <4 x float> %o1, float %sum, i64 2
  %o3 = insertelement <4 x float> %o2, float %sum, i64 3
  ret <4 x float> %o3
}

!air.fragment = !{!0}
!0 = !{ptr @phase12_gfx_ps_many_inputs, !1, !2}
!1 = !{!22}
!2 = !{!3, !4, !5, !6, !7, !8, !9, !10, !11, !12, !13, !14, !15, !16, !17, !18, !19, !20, !21, !23}
!3 = !{i32 0, !"air.fragment_input", !"air.center", !"air.perspective", !"air.arg_type_name", !"float", !"air.arg_name", !"v0"}
!4 = !{i32 1, !"air.fragment_input", !"air.center", !"air.perspective", !"air.arg_type_name", !"float", !"air.arg_name", !"v1"}
!5 = !{i32 2, !"air.fragment_input", !"air.center", !"air.perspective", !"air.arg_type_name", !"float", !"air.arg_name", !"v2"}
!6 = !{i32 3, !"air.fragment_input", !"air.center", !"air.perspective", !"air.arg_type_name", !"float", !"air.arg_name", !"v3"}
!7 = !{i32 4, !"air.fragment_input", !"air.center", !"air.perspective", !"air.arg_type_name", !"float", !"air.arg_name", !"v4"}
!8 = !{i32 5, !"air.fragment_input", !"air.center", !"air.perspective", !"air.arg_type_name", !"float", !"air.arg_name", !"v5"}
!9 = !{i32 6, !"air.fragment_input", !"air.center", !"air.perspective", !"air.arg_type_name", !"float", !"air.arg_name", !"v6"}
!10 = !{i32 7, !"air.fragment_input", !"air.center", !"air.perspective", !"air.arg_type_name", !"float", !"air.arg_name", !"v7"}
!11 = !{i32 8, !"air.fragment_input", !"air.center", !"air.perspective", !"air.arg_type_name", !"float", !"air.arg_name", !"v8"}
!12 = !{i32 9, !"air.fragment_input", !"air.center", !"air.perspective", !"air.arg_type_name", !"float", !"air.arg_name", !"v9"}
!13 = !{i32 10, !"air.fragment_input", !"air.center", !"air.perspective", !"air.arg_type_name", !"float", !"air.arg_name", !"v10"}
!14 = !{i32 11, !"air.fragment_input", !"air.center", !"air.perspective", !"air.arg_type_name", !"float", !"air.arg_name", !"v11"}
!15 = !{i32 12, !"air.fragment_input", !"air.center", !"air.perspective", !"air.arg_type_name", !"float", !"air.arg_name", !"v12"}
!16 = !{i32 13, !"air.fragment_input", !"air.center", !"air.perspective", !"air.arg_type_name", !"float", !"air.arg_name", !"v13"}
!17 = !{i32 14, !"air.fragment_input", !"air.center", !"air.perspective", !"air.arg_type_name", !"float", !"air.arg_name", !"v14"}
!18 = !{i32 15, !"air.fragment_input", !"air.center", !"air.perspective", !"air.arg_type_name", !"float", !"air.arg_name", !"v15"}
!19 = !{i32 16, !"air.fragment_input", !"air.center", !"air.perspective", !"air.arg_type_name", !"float", !"air.arg_name", !"v16"}
!20 = !{i32 17, !"air.fragment_input", !"air.center", !"air.perspective", !"air.arg_type_name", !"float", !"air.arg_name", !"v17"}
!21 = !{i32 18, !"air.fragment_input", !"air.center", !"air.perspective", !"air.arg_type_name", !"float", !"air.arg_name", !"v18"}
!23 = !{i32 19, !"air.fragment_input", !"air.center", !"air.perspective", !"air.arg_type_name", !"float", !"air.arg_name", !"v19"}
!22 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4", !"air.arg_name", !"color"}
