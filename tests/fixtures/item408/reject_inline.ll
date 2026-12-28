; Item 408 hand-written partial inline failure fixture (original test text)
target triple = "air64_v28-apple-macosx26.7.0"

define <4 x float> @item408_bad_helper(<4 x float> %color) {
entry:
  %c0 = icmp eq i32 0, 0
  br i1 %c0, label %a, label %b
a:
  ret <4 x float> %color
b:
  ret void
}

define <4 x float> @item408_dualv4_ps(<4 x float> %pos, <4 x float> %color) {
entry:
  %r = call <4 x float> @item408_bad_helper(<4 x float> %color)
  ret <4 x float> %r
}

!air.fragment = !{!0}
!0 = !{ptr @item408_dualv4_ps, !1, !2}
!1 = !{!3}
!2 = !{!4, !5}
!3 = !{!"air.render_target", i32 0, !"air.arg_type_name", !"float4"}
!4 = !{i32 0, !"air.position", !"air.center", !"air.perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"pos", !"air.arg_unused"}
!5 = !{i32 1, !"air.fragment_input", !"generated(item408vary0)", !"air.center", !"air.perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"color"}
