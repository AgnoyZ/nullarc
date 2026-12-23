; Hand-written synthetic AIR vertex shader (Wave 15B Item 264): real-app `realapp_vs` shape.
; Reproduces the sparse Metal binding layout that the real-app probe exercises:
;   - `VIn in [[stage_in]]` flattened into two `air.vertex_input` arguments (locations 0 and 1),
;   - `constant Xform &x [[buffer(1)]]` as the shader's ONLY buffer argument (dense compiler slot 0 maps to
;     Metal buffer index 1; there is no buffer(0) argument in the AIR metadata),
;   - export [[position]] + two vertex_output varyings (color VAR0, uv VAR1) through the GFX11 NGG-VS ring.
;
; SPDX-License-Identifier: MIT

target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f16:16:16-f32:32:32"
target triple = "air64-apple-macosx15.0.0"

%struct.wave15b_xform = type { <4 x float>, <4 x float> }

define <{ <4 x float>, <4 x float>, <2 x float> }> @wave15b_realapp_vs(<4 x float> %pos, <4 x float> %color, ptr addrspace(2) readonly align 16 %x) {
entry:
  %rect = load <4 x float>, ptr addrspace(2) %x, align 16
  %tint_ptr = getelementptr inbounds %struct.wave15b_xform, ptr addrspace(2) %x, i64 0, i32 1
  %tint = load <4 x float>, ptr addrspace(2) %tint_ptr, align 16

  %px = extractelement <4 x float> %pos, i64 0
  %py = extractelement <4 x float> %pos, i64 1
  %pz = extractelement <4 x float> %pos, i64 2

  %rx = extractelement <4 x float> %rect, i64 0
  %ry = extractelement <4 x float> %rect, i64 1
  %rw = extractelement <4 x float> %rect, i64 2
  %rh = extractelement <4 x float> %rect, i64 3

  %fx = fmul fast float %px, %rw
  %ax = fadd fast float %fx, %rx
  %ax2 = fmul fast float %ax, 2.000000e+00
  %nx = fsub fast float %ax2, 1.000000e+00

  %fy = fmul fast float %py, %rh
  %ay = fadd fast float %fy, %ry
  %ay2 = fmul fast float %ay, 2.000000e+00
  %ny = fsub fast float %ay2, 1.000000e+00

  %oc = fmul fast <4 x float> %color, %tint

  %p0 = insertelement <4 x float> undef, float %nx, i64 0
  %p1 = insertelement <4 x float> %p0, float %ny, i64 1
  %p2 = insertelement <4 x float> %p1, float %pz, i64 2
  %p3 = insertelement <4 x float> %p2, float 1.000000e+00, i64 3

  %uv0 = insertelement <2 x float> undef, float %px, i64 0
  %uv1 = insertelement <2 x float> %uv0, float %py, i64 1

  %r0 = insertvalue <{ <4 x float>, <4 x float>, <2 x float> }> undef, <4 x float> %p3, 0
  %r1 = insertvalue <{ <4 x float>, <4 x float>, <2 x float> }> %r0, <4 x float> %oc, 1
  %r2 = insertvalue <{ <4 x float>, <4 x float>, <2 x float> }> %r1, <2 x float> %uv1, 2
  ret <{ <4 x float>, <4 x float>, <2 x float> }> %r2
}

!air.vertex = !{!0}
!0 = !{ptr @wave15b_realapp_vs, !1, !2}
!1 = !{!3, !4, !5}
!2 = !{!6, !7, !8}
!3 = !{!"air.position", !"air.arg_type_name", !"float4", !"air.arg_name", !"position"}
!4 = !{!"air.vertex_output", !"air.arg_type_name", !"float4", !"air.arg_name", !"color"}
!5 = !{!"air.vertex_output", !"air.arg_type_name", !"float2", !"air.arg_name", !"uv"}
!6 = !{i32 0, !"air.vertex_input", !"air.location_index", i32 0, i32 1, !"air.arg_type_name", !"float4", !"air.arg_name", !"pos"}
!7 = !{i32 1, !"air.vertex_input", !"air.location_index", i32 1, i32 1, !"air.arg_type_name", !"float4", !"air.arg_name", !"color"}
!8 = !{i32 2, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 32, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"wave15b_xform", !"air.arg_name", !"x"}
