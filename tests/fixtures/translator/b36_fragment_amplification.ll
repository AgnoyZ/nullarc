; SPDX-License-Identifier: MIT
; Synthetic B-36 fragment fixture: a fragment shader reading both
; [[amplification_id]] and [[amplification_count]]. With count 2 the translator
; must declare OpCapability MultiView and a Flat-decorated BuiltIn ViewIndex
; input, and bind constant 2 for the count; with count 1 it must keep constants
; 0 and 1 and declare neither MultiView nor ViewIndex.
target datalayout = "e-p:64:64:64"
target triple = "air64-apple-macosx14.0.0"

define i16 @va_frag(i16 %amp, i16 %count) local_unnamed_addr #0 {
  %sum = add i16 %amp, %count
  ret i16 %sum
}

attributes #0 = { nounwind }

!air.fragment = !{!0}
!0 = !{ptr @va_frag, !1, !3}
!1 = !{!2}
!2 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"ushort", !"air.arg_name", !"color"}
!3 = !{!4, !5}
!4 = !{i32 0, !"air.amplification_id", !"air.arg_type_name", !"ushort", !"air.arg_name", !"amp"}
!5 = !{i32 1, !"air.amplification_count", !"air.arg_type_name", !"ushort", !"air.arg_name", !"count"}
