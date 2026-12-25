; SPDX-License-Identifier: MIT
; Wave 18C (Item 273) synthetic fragment shader: live texturecube rejection fixture.
; Same as w18c_ps_unused_cube_live_2darray.ll but the texturecube argument is LIVE (no air.arg_unused):
; it must be rejected pre-dlopen with an exact live arg diagnostic before any dlopen.
;
; Wave 18C (Item 273) synthetic SceneKit-like fragment shader:
;   arg 0: live [[position]] (air.position) -> ps_uses_frag_coord, POS_FLOAT_ENA, SPI_BARYC_CNTL=0x00000000
;   arg 1: live perspective varying (air.fragment_input)
;   arg 2: LIVE texturecube<float, access::sample> (no air.arg_unused) -> rejected pre-dlopen
;   arg 3: live texture2d_array<float, access::sample>
;   arg 4: live sampler
; Compiles through the untouched live libnullarc_air_nir.dylib with NVMTL_AIR_COMPILER_GFX_TEX_EXT=1 (no TEX3D
; needed) and passes the shared GFX11 SPI_BARYC_CNTL 1x whitelist (CENTER + POS_FLOAT_ENA).

target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f16:16:16-f32:32:32"
target triple = "air64-apple-macosx15.0.0"

declare { <4 x float>, i8 } @air.sample_texture_2d_array.v4f32(ptr addrspace(1), ptr addrspace(2), <2 x float>, i32, i1, <2 x i32>, i1, float, float, i32)

define <4 x float> @w18c_ps_unused_cube_live_2darray(<4 x float> %frag_pos, <2 x float> %uv, ptr addrspace(1) %env, ptr addrspace(1) %layers, ptr addrspace(2) %smp) {
entry:
  %s = call { <4 x float>, i8 } @air.sample_texture_2d_array.v4f32(ptr addrspace(1) %layers, ptr addrspace(2) %smp, <2 x float> %uv, i32 0, i1 false, <2 x i32> zeroinitializer, i1 true, float 0.000000e+00, float 0.000000e+00, i32 0)
  %texel = extractvalue { <4 x float>, i8 } %s, 0
  %px = extractelement <4 x float> %frag_pos, i64 0
  %py = extractelement <4 x float> %frag_pos, i64 1
  %p0 = insertelement <4 x float> undef, float %px, i64 0
  %p1 = insertelement <4 x float> %p0, float %py, i64 1
  %p2 = insertelement <4 x float> %p1, float 0.000000e+00, i64 2
  %p3 = insertelement <4 x float> %p2, float 1.000000e+00, i64 3
  %out = fadd fast <4 x float> %texel, %p3
  ret <4 x float> %out
}

!air.fragment = !{!0}
!0 = !{ptr @w18c_ps_unused_cube_live_2darray, !1, !2}
!1 = !{!3}
!2 = !{!4, !5, !6, !7, !8}
!3 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4", !"air.arg_name", !"color"}
!4 = !{i32 0, !"air.position", !"air.center", !"air.no_perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"frag_pos"}
!5 = !{i32 1, !"air.fragment_input", !"air.center", !"air.perspective", !"air.arg_type_name", !"float2", !"air.arg_name", !"uv"}
!6 = !{i32 2, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.sample", !"air.arg_type_name", !"texturecube<float, access::sample>", !"air.arg_name", !"env"}
!7 = !{i32 3, !"air.texture", !"air.location_index", i32 1, i32 1, !"air.sample", !"air.arg_type_name", !"texture2d_array<float, access::sample>", !"air.arg_name", !"layers"}
!8 = !{i32 4, !"air.sampler", !"air.location_index", i32 0, i32 1, !"air.arg_type_name", !"sampler", !"air.arg_name", !"smp"}
