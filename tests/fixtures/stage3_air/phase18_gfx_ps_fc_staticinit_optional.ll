; Hand-written synthetic AIR fragment shader: Phase 18 / Wave 18A-2 real Apple function-constant indirection,
; optional bool variant (metadata i1 false). An omitted optional constant must fold to false (identical to an
; explicit zero specialization), while an explicit true specialization must change the ISA.
;
; SPDX-License-Identifier: MIT

target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f16:16:16-f32:32:32"
target triple = "air64-apple-macosx15.0.0"

@fc_option_local = internal unnamed_addr addrspace(2) global i8 undef, align 1
@fc_option.MTL_FC_INIT_0_b = internal unnamed_addr addrspace(2) externally_initialized constant i8 undef, section "air.fc_initializer", align 1
@llvm.global_ctors = appending global [1 x { i32, ptr, ptr }] [{ i32, ptr, ptr } { i32 65535, ptr @_GLOBAL__sub_I_phase18_gfx_ps_fc_staticinit_optional.metal, ptr null }]

define internal void @_GLOBAL__sub_I_phase18_gfx_ps_fc_staticinit_optional.metal() #0 section "air.static_init" {
  %1 = load i8, ptr addrspace(2) @fc_option.MTL_FC_INIT_0_b, align 1
  store i8 %1, ptr addrspace(2) @fc_option_local, align 1
  ret void
}

define <4 x float> @phase18_gfx_ps_fc_staticinit_optional(<2 x float> %uv) {
entry:
  %v = load i8, ptr addrspace(2) @fc_option_local, align 1
  %c = icmp ne i8 %v, 0
  %r = select i1 %c, <4 x float> <float 2.500000e-01, float 5.000000e-01, float 7.500000e-01, float 1.000000e+00>, <4 x float> <float 7.500000e-01, float 5.000000e-01, float 2.500000e-01, float 1.000000e+00>
  ret <4 x float> %r
}

!air.fragment = !{!0}
!0 = !{ptr @phase18_gfx_ps_fc_staticinit_optional, !1, !2}
!1 = !{!3}
!2 = !{!4}
!3 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4", !"air.arg_name", !"color"}
!4 = !{i32 0, !"air.fragment_input", !"air.center", !"air.perspective", !"air.arg_type_name", !"float2", !"air.arg_name", !"uv"}
!5 = !{ptr addrspace(2) @fc_option.MTL_FC_INIT_0_b, !"bool", !"kFcOption", i32 0, i1 false}
!air.function_constants = !{!5}
