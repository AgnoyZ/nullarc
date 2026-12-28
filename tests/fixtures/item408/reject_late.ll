; Item 408 hand-written late body rejection fixture (original test text)
target triple = "air64_v28-apple-macosx26.7.0"

define <4 x float> @item408_dualv4_ps(<4 x float> %pos, <4 x float> %color) {
entry:
  %bad = item408_unknown_op i32 1, 2
  ret <4 x float> %color
}

!air.fragment = !{!0}
!0 = !{ptr @item408_dualv4_ps, !1, !2}
!1 = !{!3}
!2 = !{!4, !5}
!3 = !{!"air.render_target", i32 0, !"air.arg_type_name", !"float4"}
!4 = !{i32 0, !"air.position", !"air.center", !"air.perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"pos", !"air.arg_unused"}
!5 = !{i32 1, !"air.fragment_input", !"generated(item408vary0)", !"air.center", !"air.perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"color"}
