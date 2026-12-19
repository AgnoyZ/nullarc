; Hand-written synthetic AIR fragment shader: Phase 12 air.pack.unorm.rgb565.v3f16 packing.
; Converts an interpolated 3-component normal to half, packs RGB565, then widens the packed
; value back to a float MRT0 color.
;
; SPDX-License-Identifier: MIT

target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f16:16:16-f32:32:32"
target triple = "air64-apple-macosx15.0.0"

declare i16 @air.pack.unorm.rgb565.v3f16(<3 x half>)

define <4 x float> @phase12_gfx_ps_rgb565_pack(<3 x float> %rgb) {
entry:
  %h = fptrunc <3 x float> %rgb to <3 x half>
  %packed = call i16 @air.pack.unorm.rgb565.v3f16(<3 x half> %h)
  %u = zext i16 %packed to i32
  %f = uitofp i32 %u to float
  %o0 = insertelement <4 x float> undef, float %f, i64 0
  %o1 = insertelement <4 x float> %o0, float %f, i64 1
  %o2 = insertelement <4 x float> %o1, float %f, i64 2
  %o3 = insertelement <4 x float> %o2, float %f, i64 3
  ret <4 x float> %o3
}

!air.fragment = !{!0}
!0 = !{ptr @phase12_gfx_ps_rgb565_pack, !1, !2}
!1 = !{!3}
!2 = !{!4}
!3 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4", !"air.arg_name", !"color"}
!4 = !{i32 0, !"air.fragment_input", !"air.center", !"air.perspective", !"air.arg_type_name", !"float3", !"air.arg_name", !"rgb"}
