; Hand-written synthetic AIR module: Phase 16 visible-function table/reference classification fixture.
; A visible-function reference (`@custom_fn.MTL_VISIBLE_FN_REF`) and a visible-function table metadata node need
; indirect-call support that the AIR->NIR->ACO front end deliberately does not lower. It must be classified
; deterministically and fail closed (UNSUPPORTED:VISFN:ref / UNSUPPORTED:VISFN:table), never crash or reach ACO.
;
; SPDX-License-Identifier: MIT

target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f16:16:16-f32:32:32"
target triple = "air64-apple-macosx15.0.0"

declare void @custom_fn.MTL_VISIBLE_FN_REF()

define void @phase16_visible_fn_ref(ptr addrspace(2) %params) {
entry:
  ret void
}

define void @phase16_visible_fn_dispatch() {
entry:
  call void @phase16_visible_fn_ref(ptr addrspace(2) null)
  ret void
}

!air.kernel = !{!0}
!0 = !{ptr @phase16_visible_fn_ref, !1, !2}
!1 = !{}
!2 = !{}
!air.visible_function_table = !{!3}
!3 = !{!"air.visible_function_table_entry", ptr @custom_fn.MTL_VISIBLE_FN_REF}
