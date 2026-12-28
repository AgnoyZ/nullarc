; Item 405 hand-written dual-vec4 fragment fixture (original test text)
target triple = "air64_v28-apple-macosx26.7.0"

define <4 x float> @item405_dualv4_ps(<4 x float> %pos, <4 x float> %color) {
entry:
  ret <4 x float> %color
}

!air.fragment = !{!0}
!0 = !{ptr @item405_dualv4_ps, !1, !2}
!1 = !{!3}
!2 = !{!4, !5}
!3 = !{!"air.render_target", i32 0, !"air.arg_type_name", !"float4"}
!4 = !{i32 0, !"air.position", !"air.center", !"air.perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"pos", !"air.arg_unused"}
!5 = !{i32 1, !"air.fragment_input", !"generated(item405vary0)", !"air.center", !"air.perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"color"}
