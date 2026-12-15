; SPDX-License-Identifier: MIT
; Synthetic B-36 fixture: a vertex shader reading [[amplification_id]] into the
; x lane of its position and [[amplification_count]] into the y lane.
target datalayout = "e-p:64:64:64"
target triple = "air64-apple-macosx14.0.0"

define <4 x float> @va_vert(i16 %amp, i16 %count) local_unnamed_addr #0 {
  %wide = zext i16 %amp to i32
  %f = uitofp i32 %wide to float
  %v0 = insertelement <4 x float> zeroinitializer, float %f, i64 0
  %countw = zext i16 %count to i32
  %countf = uitofp i32 %countw to float
  %v = insertelement <4 x float> %v0, float %countf, i64 1
  ret <4 x float> %v
}

attributes #0 = { nounwind }

!air.vertex = !{!0}
!0 = !{ptr @va_vert, !1, !3}
!1 = !{!2}
!2 = !{i32 0, !"air.position", !"air.arg_type_name", !"float4", !"air.arg_name", !"pos"}
!3 = !{!4, !5}
!4 = !{i32 0, !"air.amplification_id", !"air.arg_type_name", !"ushort", !"air.arg_name", !"amp"}
!5 = !{i32 1, !"air.amplification_count", !"air.arg_type_name", !"ushort", !"air.arg_name", !"count"}
