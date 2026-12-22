/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_g2_resolve_air.h - Wave 14 W14-NM1 built-in AIR shaders for the native GFX11 4x MSAA resolve pass.
 *
 * The runtime compiles these through the same Graphics ABI v2 AIR -> NIR -> ACO path as application shaders
 * (no hand-assembled ISA, no libnullarc_air_nir ABI change). The fragment shader reads the four linear
 * sample-split MSAA color planes through four 2D T# descriptors at Set-0 offsets 0/32/64/96 with
 * air.read_texture_2d (texelFetch) and outputs their exact 1/4 box-filter average.
 *
 * Kept byte-identical with tests/fixtures/stage3_air_nir/g2_resolve_vs.ll and g2_resolve_ps.ll.
 */
#ifndef NVMTL_G2_RESOLVE_AIR_H
#define NVMTL_G2_RESOLVE_AIR_H

static const char nvmtl_g2_resolve_vs_air[] =
    "; SPDX-License-Identifier: MIT\n"
    "; Wave 14 W14-NM1 synthetic AIR vertex shader for the native G2 4x MSAA resolve pass.\n"
    "; Fullscreen triangle from [[vertex_id]] exporting [[position]] and normalized [[stage_in]] UV\n"
    "; through the GFX11 NGG-VS attribute ring (no vertex buffer needed).\n"
    "target datalayout = \"e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f16:16:16-f32:32:32\"\n"
    "target triple = \"air64-apple-macosx15.0.0\"\n"
    "\n"
    "define <{ <4 x float>, <2 x float> }> @g2_resolve_vs(i32 %vid) {\n"
    "entry:\n"
    "  %is1 = icmp eq i32 %vid, 1\n"
    "  %is2 = icmp eq i32 %vid, 2\n"
    "  %px = select i1 %is1, float 3.000000e+00, float -1.000000e+00\n"
    "  %py = select i1 %is2, float 3.000000e+00, float -1.000000e+00\n"
    "  %p0 = insertelement <4 x float> undef, float %px, i64 0\n"
    "  %p1 = insertelement <4 x float> %p0, float %py, i64 1\n"
    "  %p2 = insertelement <4 x float> %p1, float 0.000000e+00, i64 2\n"
    "  %pos = insertelement <4 x float> %p2, float 1.000000e+00, i64 3\n"
    "  %hx = fmul float %px, 5.000000e-01\n"
    "  %ux = fadd float %hx, 5.000000e-01\n"
    "  %hy = fmul float %py, 5.000000e-01\n"
    "  %uy = fadd float %hy, 5.000000e-01\n"
    "  %u0 = insertelement <2 x float> undef, float %ux, i64 0\n"
    "  %uv = insertelement <2 x float> %u0, float %uy, i64 1\n"
    "  %r0 = insertvalue <{ <4 x float>, <2 x float> }> undef, <4 x float> %pos, 0\n"
    "  %r1 = insertvalue <{ <4 x float>, <2 x float> }> %r0, <2 x float> %uv, 1\n"
    "  ret <{ <4 x float>, <2 x float> }> %r1\n"
    "}\n"
    "\n"
    "!air.vertex = !{!0}\n"
    "!0 = !{ptr @g2_resolve_vs, !1, !2}\n"
    "!1 = !{!3, !4}\n"
    "!2 = !{!5}\n"
    "!3 = !{!\"air.position\", !\"air.arg_type_name\", !\"float4\", !\"air.arg_name\", !\"position\"}\n"
    "!4 = !{!\"air.vertex_output\", !\"air.arg_type_name\", !\"float2\", !\"air.arg_name\", !\"uv\"}\n"
    "!5 = !{i32 0, !\"air.vertex_id\", !\"air.arg_type_name\", !\"uint\", !\"air.arg_name\", !\"vid\"}\n";

static const char nvmtl_g2_resolve_ps_air[] =
    "; SPDX-License-Identifier: MIT\n"
    "; Wave 14 W14-NM1 synthetic AIR fragment shader for the native G2 4x MSAA resolve pass.\n"
    "; Reads the four linear sample-split MSAA planes through four Set-0 2D T# descriptors with\n"
    "; texelFetch (air.read_texture_2d) and outputs the exact 1/4 box-filter average.\n"
    "target datalayout = \"e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f16:16:16-f32:32:32\"\n"
    "target triple = \"air64-apple-macosx15.0.0\"\n"
    "\n"
    "declare i32 @air.get_width_texture_2d(ptr addrspace(1), i32)\n"
    "declare i32 @air.get_height_texture_2d(ptr addrspace(1), i32)\n"
    "declare { <4 x float>, i8 } @air.read_texture_2d.v4f32(ptr addrspace(1), ptr addrspace(2), <2 x i32>, <2 x i32>, i32, i32)\n"
    "\n"
    "define <4 x float> @g2_resolve_ps(<2 x float> %uv, ptr addrspace(1) %t0, ptr addrspace(1) %t1, ptr addrspace(1) %t2, ptr addrspace(1) %t3) {\n"
    "entry:\n"
    "  %w = call i32 @air.get_width_texture_2d(ptr addrspace(1) %t0, i32 0)\n"
    "  %h = call i32 @air.get_height_texture_2d(ptr addrspace(1) %t0, i32 0)\n"
    "  %u = extractelement <2 x float> %uv, i64 0\n"
    "  %v = extractelement <2 x float> %uv, i64 1\n"
    "  %wf = uitofp i32 %w to float\n"
    "  %hf = uitofp i32 %h to float\n"
    "  %sx = fmul float %u, %wf\n"
    "  %sy = fmul float %v, %hf\n"
    "  %ix = fptoui float %sx to i32\n"
    "  %iy = fptoui float %sy to i32\n"
    "  %c0 = insertelement <2 x i32> undef, i32 %ix, i64 0\n"
    "  %coord = insertelement <2 x i32> %c0, i32 %iy, i64 1\n"
    "  %r0 = call { <4 x float>, i8 } @air.read_texture_2d.v4f32(ptr addrspace(1) %t0, ptr addrspace(2) null, <2 x i32> %coord, <2 x i32> zeroinitializer, i32 0, i32 0)\n"
    "  %p0 = extractvalue { <4 x float>, i8 } %r0, 0\n"
    "  %r1 = call { <4 x float>, i8 } @air.read_texture_2d.v4f32(ptr addrspace(1) %t1, ptr addrspace(2) null, <2 x i32> %coord, <2 x i32> zeroinitializer, i32 0, i32 0)\n"
    "  %p1 = extractvalue { <4 x float>, i8 } %r1, 0\n"
    "  %r2 = call { <4 x float>, i8 } @air.read_texture_2d.v4f32(ptr addrspace(1) %t2, ptr addrspace(2) null, <2 x i32> %coord, <2 x i32> zeroinitializer, i32 0, i32 0)\n"
    "  %p2 = extractvalue { <4 x float>, i8 } %r2, 0\n"
    "  %r3 = call { <4 x float>, i8 } @air.read_texture_2d.v4f32(ptr addrspace(1) %t3, ptr addrspace(2) null, <2 x i32> %coord, <2 x i32> zeroinitializer, i32 0, i32 0)\n"
    "  %p3 = extractvalue { <4 x float>, i8 } %r3, 0\n"
    "  %s01 = fadd fast <4 x float> %p0, %p1\n"
    "  %s23 = fadd fast <4 x float> %p2, %p3\n"
    "  %sum = fadd fast <4 x float> %s01, %s23\n"
    "  %avg = fmul fast <4 x float> %sum, <float 2.500000e-01, float 2.500000e-01, float 2.500000e-01, float 2.500000e-01>\n"
    "  ret <4 x float> %avg\n"
    "}\n"
    "\n"
    "!air.fragment = !{!0}\n"
    "!0 = !{ptr @g2_resolve_ps, !1, !2}\n"
    "!1 = !{!3}\n"
    "!2 = !{!4, !5, !6, !7, !8}\n"
    "!3 = !{!\"air.render_target\", i32 0, i32 0, !\"air.arg_type_name\", !\"float4\", !\"air.arg_name\", !\"color\"}\n"
    "!4 = !{i32 0, !\"air.fragment_input\", !\"air.center\", !\"air.perspective\", !\"air.arg_type_name\", !\"float2\", !\"air.arg_name\", !\"uv\"}\n"
    "!5 = !{i32 1, !\"air.texture\", !\"air.location_index\", i32 0, i32 1, !\"air.read\", !\"air.arg_type_name\", !\"texture2d<float, access::read>\", !\"air.arg_name\", !\"t0\"}\n"
    "!6 = !{i32 2, !\"air.texture\", !\"air.location_index\", i32 1, i32 1, !\"air.read\", !\"air.arg_type_name\", !\"texture2d<float, access::read>\", !\"air.arg_name\", !\"t1\"}\n"
    "!7 = !{i32 3, !\"air.texture\", !\"air.location_index\", i32 2, i32 1, !\"air.read\", !\"air.arg_type_name\", !\"texture2d<float, access::read>\", !\"air.arg_name\", !\"t2\"}\n"
    "!8 = !{i32 4, !\"air.texture\", !\"air.location_index\", i32 3, i32 1, !\"air.read\", !\"air.arg_type_name\", !\"texture2d<float, access::read>\", !\"air.arg_name\", !\"t3\"}\n";

#endif /* NVMTL_G2_RESOLVE_AIR_H */
