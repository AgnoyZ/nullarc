; Hand-written synthetic AIR fragment shader: Phase 16 MRT1-only + air.discard_fragment regression fixture.
; Exports only render_target(1) (half2) and discards through a helper that ends in `unreachable`, which is the
; shape that used to leave a helper `unreachable` as a nested kernel `jump_return` and produce an ACO dominance
; error (`Definition of ... does not dominate use: exp ... mrt0`). The Phase 16 inliner fix must lower this to
; valid GFX11 PS ISA with a sparse MRT1-only color export.
;
; SPDX-License-Identifier: MIT

target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f16:16:16-f32:32:32"
target triple = "air64-apple-macosx15.0.0"

declare void @air.discard_fragment()

define void @phase16_discard_helper(i32 %x) {
entry:
  %zero = icmp eq i32 %x, 0
  br i1 %zero, label %do_discard, label %done
do_discard:
  call void @air.discard_fragment()
  unreachable
done:
  ret void
}

define <2 x half> @phase16_gfx_ps_mrt1_discard(<2 x float> %uv) {
entry:
  %u = extractelement <2 x float> %uv, i64 0
  %v = extractelement <2 x float> %uv, i64 1
  %cond = fcmp ogt float %u, 5.000000e-01
  %xi = zext i1 %cond to i32
  call void @phase16_discard_helper(i32 %xi)
  %c0 = insertelement <2 x half> undef, half 0xH0000, i64 0
  %c1 = insertelement <2 x half> %c0, half 0xH3C00, i64 1
  %r0 = insertelement <2 x half> %c1, half 0xH3800, i64 0
  ret <2 x half> %r0
}

!air.fragment = !{!0}
!0 = !{ptr @phase16_gfx_ps_mrt1_discard, !1, !2}
!1 = !{!3}
!2 = !{!4}
!3 = !{!"air.render_target", i32 1, i32 0, !"air.arg_type_name", !"half2", !"air.arg_name", !"color"}
!4 = !{i32 0, !"air.fragment_input", !"air.center", !"air.perspective", !"air.arg_type_name", !"float2", !"air.arg_name", !"uv"}
