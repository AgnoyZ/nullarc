; SPDX-License-Identifier: MIT
; Wave 18C (Item 273) synthetic AIR fragment shader: full scalar function-constant type matrix (PS).
Declares every scalar FC family accepted by the loader (bool/char/uchar/short/ushort/int/uint/half/
; float/long/ulong) and folds each value into the RGBA output so every constant is observable in NIR/ISA.

target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f16:16:16-f32:32:32"
target triple = "air64-apple-macosx15.0.0"

@fc_b.MTL_FC_INIT_0_b = internal addrspace(2) externally_initialized constant i8 undef, section "air.fc_initializer", align 1
@fc_c.MTL_FC_INIT_1_c = internal addrspace(2) externally_initialized constant i8 undef, section "air.fc_initializer", align 1
@fc_uc.MTL_FC_INIT_2_uc = internal addrspace(2) externally_initialized constant i8 undef, section "air.fc_initializer", align 1
@fc_s.MTL_FC_INIT_3_s = internal addrspace(2) externally_initialized constant i16 undef, section "air.fc_initializer", align 2
@fc_us.MTL_FC_INIT_4_us = internal addrspace(2) externally_initialized constant i16 undef, section "air.fc_initializer", align 2
@fc_i.MTL_FC_INIT_5_i = internal addrspace(2) externally_initialized constant i32 undef, section "air.fc_initializer", align 4
@fc_u.MTL_FC_INIT_6_u = internal addrspace(2) externally_initialized constant i32 undef, section "air.fc_initializer", align 4
@fc_h.MTL_FC_INIT_7_h = internal addrspace(2) externally_initialized constant half undef, section "air.fc_initializer", align 2
@fc_f.MTL_FC_INIT_8_f = internal addrspace(2) externally_initialized constant float undef, section "air.fc_initializer", align 4
@fc_l.MTL_FC_INIT_9_l = internal addrspace(2) externally_initialized constant i64 undef, section "air.fc_initializer", align 8
@fc_ul.MTL_FC_INIT_10_ul = internal addrspace(2) externally_initialized constant i64 undef, section "air.fc_initializer", align 8

define <4 x float> @w18c_ps_fc_scalars(<2 x float> %uv) {
entry:
  %u = extractelement <2 x float> %uv, i64 0
  %v = extractelement <2 x float> %uv, i64 1
  %xb = load i8, ptr addrspace(2) @fc_b.MTL_FC_INIT_0_b, align 1
  %xbb = icmp ne i8 %xb, 0
  %fb = uitofp i1 %xbb to float
  %xc = load i8, ptr addrspace(2) @fc_c.MTL_FC_INIT_1_c, align 1
  %xci = sext i8 %xc to i32
  %fc = sitofp i32 %xci to float
  %xuc = load i8, ptr addrspace(2) @fc_uc.MTL_FC_INIT_2_uc, align 1
  %xuci = zext i8 %xuc to i32
  %fuc = uitofp i32 %xuci to float
  %xs = load i16, ptr addrspace(2) @fc_s.MTL_FC_INIT_3_s, align 2
  %xsi = sext i16 %xs to i32
  %fs = sitofp i32 %xsi to float
  %xus = load i16, ptr addrspace(2) @fc_us.MTL_FC_INIT_4_us, align 2
  %xusi = zext i16 %xus to i32
  %fus = uitofp i32 %xusi to float
  %xi = load i32, ptr addrspace(2) @fc_i.MTL_FC_INIT_5_i, align 4
  %fi = sitofp i32 %xi to float
  %xu = load i32, ptr addrspace(2) @fc_u.MTL_FC_INIT_6_u, align 4
  %fu = uitofp i32 %xu to float
  %xh = load half, ptr addrspace(2) @fc_h.MTL_FC_INIT_7_h, align 2
  %fh = fpext half %xh to float
  %xf = load float, ptr addrspace(2) @fc_f.MTL_FC_INIT_8_f, align 4
  %ff = fadd fast float %xf, 0.000000e+00
  %xl = load i64, ptr addrspace(2) @fc_l.MTL_FC_INIT_9_l, align 8
  %xli = trunc i64 %xl to i32
  %fl = sitofp i32 %xli to float
  %xul = load i64, ptr addrspace(2) @fc_ul.MTL_FC_INIT_10_ul, align 8
  %xuli = trunc i64 %xul to i32
  %ful = uitofp i32 %xuli to float
  %s0 = fadd fast float %fb, %fc
  %s1 = fadd fast float %s0, %fc
  %s2 = fadd fast float %s1, %fuc
  %s3 = fadd fast float %s2, %fs
  %s4 = fadd fast float %s3, %fus
  %s5 = fadd fast float %s4, %fi
  %s6 = fadd fast float %s5, %fu
  %s7 = fadd fast float %s6, %fh
  %s8 = fadd fast float %s7, %ff
  %s9 = fadd fast float %s8, %fl
  %s10 = fadd fast float %s9, %ful
  %r0 = fadd fast float %s10, %u
  %r1 = fadd fast float %s10, %v
  %o0 = insertelement <4 x float> undef, float %r0, i64 0
  %o1 = insertelement <4 x float> %o0, float %r1, i64 1
  %o2 = insertelement <4 x float> %o1, float %s10, i64 2
  %o3 = insertelement <4 x float> %o2, float %ff, i64 3
  ret <4 x float> %o3
}

!air.fragment = !{!0}
!0 = !{ptr @w18c_ps_fc_scalars, !1, !2}
!1 = !{!3}
!2 = !{!4}
!3 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4", !"air.arg_name", !"color"}
!4 = !{i32 0, !"air.fragment_input", !"air.center", !"air.perspective", !"air.arg_type_name", !"float2", !"air.arg_name", !"uv"}
!5 = !{ptr addrspace(2) @fc_b.MTL_FC_INIT_0_b, !"bool", !"b", i32 0, i1 true}
!6 = !{ptr addrspace(2) @fc_c.MTL_FC_INIT_1_c, !"char", !"c", i32 1, i1 true}
!7 = !{ptr addrspace(2) @fc_uc.MTL_FC_INIT_2_uc, !"uchar", !"uc", i32 2, i1 true}
!8 = !{ptr addrspace(2) @fc_s.MTL_FC_INIT_3_s, !"short", !"s", i32 3, i1 true}
!9 = !{ptr addrspace(2) @fc_us.MTL_FC_INIT_4_us, !"ushort", !"us", i32 4, i1 true}
!10 = !{ptr addrspace(2) @fc_i.MTL_FC_INIT_5_i, !"int", !"i", i32 5, i1 true}
!11 = !{ptr addrspace(2) @fc_u.MTL_FC_INIT_6_u, !"uint", !"u", i32 6, i1 true}
!12 = !{ptr addrspace(2) @fc_h.MTL_FC_INIT_7_h, !"half", !"h", i32 7, i1 true}
!13 = !{ptr addrspace(2) @fc_f.MTL_FC_INIT_8_f, !"float", !"f", i32 8, i1 true}
!14 = !{ptr addrspace(2) @fc_l.MTL_FC_INIT_9_l, !"long", !"l", i32 9, i1 true}
!15 = !{ptr addrspace(2) @fc_ul.MTL_FC_INIT_10_ul, !"ulong", !"ul", i32 10, i1 true}
!air.function_constants = !{!5, !6, !7, !8, !9, !10, !11, !12, !13, !14, !15}
