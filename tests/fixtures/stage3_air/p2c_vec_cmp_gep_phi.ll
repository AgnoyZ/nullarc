; Hand-authored vector CMP2, select, GEP and branch/phi diamond compute fixture.
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f16:16:16-f32:32:32"
target triple = "air64-apple-macosx15.0.0"
define void @p2c_vec_cmp_gep_phi(ptr addrspace(1) %out, <4 x float> %a, <4 x float> %b, i32 %idx) {
entry:
  %ci = icmp ult <4 x i32> <i32 1, i32 2, i32 3, i32 4>, <i32 2, i32 2, i32 2, i32 3>
  %cf = fcmp olt <4 x float> %a, %b
  %sel = select <4 x i1> %ci, <4 x float> %a, <4 x float> %b
  %p = getelementptr inbounds float, ptr addrspace(1) %out, i32 %idx
  %lane = extractelement <4 x float> %sel, i64 0
  %take = extractelement <4 x i1> %cf, i64 1
  br i1 %take, label %left, label %right
left:
  %lv = fadd float %lane, 1.000000e+00
  br label %merge
right:
  %rv = fsub float %lane, 1.000000e+00
  br label %merge
merge:
  %v = phi float [ %lv, %left ], [ %rv, %right ]
  store float %v, ptr addrspace(1) %p, align 4
  ret void
}
!air.kernel = !{!0}
!0 = !{ptr @p2c_vec_cmp_gep_phi, !1, !2}
!1 = !{}
!2 = !{!3, !4, !5, !6}
!3 = !{i32 0, !"air.buffer", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_name", !"float*", !"air.arg_name", !"out"}
!4 = !{i32 1, !"air.arg_type_name", !"float4", !"air.arg_name", !"a"}
!5 = !{i32 2, !"air.arg_type_name", !"float4", !"air.arg_name", !"b"}
!6 = !{i32 3, !"air.arg_type_name", !"uint", !"air.arg_name", !"idx"}
