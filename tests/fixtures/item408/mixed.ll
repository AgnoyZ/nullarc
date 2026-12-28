; Item 408 hand-written ownership fixture (original test text; no corpus data)
target triple = "air64_v28-apple-macosx26.7.0"

%struct.item408_item = type { i32, [2 x i32], <4 x float> }
%struct.item408_forward = type { i32, [2 x %struct.item408_item] }

@item408_lut = internal unnamed_addr addrspace(2) constant [4 x i32] [i32 1, i32 2, i32 3, i32 4], align 4

define <4 x float> @item408_helper(<4 x float> %color) {
entry:
  %r = fadd <4 x float> %color, %color
  ret <4 x float> %r
}

define <4 x float> @item408_dualv4_ps(<4 x float> %pos, <4 x float> %color) {
entry:
  %r = call <4 x float> @item408_helper(<4 x float> %color)
  ret <4 x float> %r
}

!air.fragment = !{!0}
!0 = !{ptr @item408_dualv4_ps, !1, !2}
!1 = !{!3}
!2 = !{!4, !5}
!3 = !{!"air.render_target", i32 0, !"air.arg_type_name", !"float4"}
!4 = !{i32 0, !"air.position", !"air.center", !"air.perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"pos", !"air.arg_unused"}
!5 = !{i32 1, !"air.fragment_input", !"generated(item408vary0)", !"air.center", !"air.perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"color"}
