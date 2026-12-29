; Hand-authored interpolated FS consuming color and UV.
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f16:16:16-f32:32:32"
target triple = "air64-apple-macosx15.0.0"
define <4 x float> @p2c_interp_fs(<4 x float> %color, <2 x float> %uv) {
entry:
  %u = extractelement <2 x float> %uv, i64 0
  %v = extractelement <2 x float> %uv, i64 1
  %u4 = insertelement <4 x float> undef, float %u, i64 0
  %v4 = insertelement <4 x float> %u4, float %v, i64 1
  %z4 = insertelement <4 x float> %v4, float 0.000000e+00, i64 2
  %uv4 = insertelement <4 x float> %z4, float 1.000000e+00, i64 3
  %out = fmul <4 x float> %color, %uv4
  ret <4 x float> %out
}
!air.fragment = !{!0}
!0 = !{ptr @p2c_interp_fs, !1, !2}
!1 = !{!3}
!2 = !{!4, !5}
!3 = !{!"air.render_target", i32 0, !"air.arg_type_name", !"float4"}
!4 = !{i32 0, !"air.fragment_input", !"air.center", !"air.perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"color"}
!5 = !{i32 1, !"air.fragment_input", !"air.center", !"air.perspective", !"air.arg_type_name", !"float2", !"air.arg_name", !"uv"}
