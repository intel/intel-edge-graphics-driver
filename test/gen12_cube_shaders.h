/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Intel Corporation
 *
 * Gen12 (TGL) 3D-cube vertex and clear EU shaders, extracted from a Mesa run
 * (INTEL_DEBUG=bat) at test/linux/tgl.3dcube.log via extract_shaders.py.
 *
 * The vertex shader emits UV only. The texture pass uses the shared Gen12
 * copy shader and draws each face with its own single-texture binding table.
 */
#ifndef GEN12_CUBE_SHADERS_H
#define GEN12_CUBE_SHADERS_H

#include <stdint.h>

/* Vertex shader (SIMD8), with position and UV inputs only:
 *   g2,g3 = push constants: MVP 4x4 (16 floats, g2.0..g2.7 then g3.0..g3.7)
 *   g4 = position.x, g5 = position.y, g6 = position.z  (separate VE slots)
 *   g8 = u, g9 = v   (passthrough)
 *   URB write offset 0 = VUE header(g10-13)+clip pos(g14-17);
 *   URB write offset 2 = varyings (u,v in g119,g120)
 *   Dispatch GRF start = 2 (push const). */
static const uint32_t gen12_cube_vs[] = {
	0x21120041, 0x05010258, 0x21130041, 0x05010270, 0x21140041, 0x05010268, 0x21150041, 0x05010280, 0xe11e0040,
	0x3f000c00, 0x00030061, 0x0a054220, 0x00000000, 0x00000000, 0x00030061, 0x0b054220, 0x00000000, 0x00000000,
	0x00030061, 0x0d054220, 0x00000000, 0x00000000, 0x00030061, 0x0c054220, 0x00000000, 0x00000000, 0xe116075b,
	0x04021200, 0xe117075b, 0x04021308, 0xe118075b, 0x04021430, 0xe119075b, 0x04021528, 0xe17b0761, 0x00101e05,
	0xe11a055b, 0x06031600, 0xe11b055b, 0x06031708, 0xe11c055b, 0x06031830, 0xe11d055b, 0x06031928, 0x210e0440,
	0x03101a08, 0x210f0440, 0x03101b30, 0x21100440, 0x03101c48, 0x21110440, 0x03101d50, 0x00039031, 0x00000000,
	0x600e010c, 0x02000a44, 0x61770061, 0x00100800, 0x61780061, 0x00100900, 0x80033061, 0x7f050220, 0x00460105,
	0x00000000, 0x80000101, 0x00000000, 0x00000000, 0x00000000, 0x00030131, 0x00000004, 0x604e7f0c, 0x02007744,
}; /* 72 dwords */

/* Clear pixel shader (SIMD16): writes a solid color read from push constants
 * (g2.3=R, g2.7=G, g3.3=B, g3.7=A) to the RT. EOT. */
static const uint32_t gen12_cube_clear_ps[] = {
	0x607e0061, 0x00110278, 0x60780061, 0x00110280, 0x607a0061, 0x00110378,
	0x607c0061, 0x00110380, 0x00040132, 0x00000004, 0x50007e14, 0x00c47834,
}; /* 12 dwords */

/* Clear pixel shader (SIMD16), self-contained solid BLACK (no push constants):
 * SIMD16 float immediates into the RT-write payload r113/r115/r117/r119 =
 * (0,0,0,1) then send.rc EOT. Same immediate-mov derivation as the Gen12
 * solid-color kernel in build_render_bb.h. Used for iegd's 3D clear pass. */
static const uint32_t gen12_cube_clear_black_ps[] = {
	0x00040061, 0x71054aa0, 0x00000000, 0x00000000, /* mov (16) r113 = 0.0 (R) */
	0x00040061, 0x73054aa0, 0x00000000, 0x00000000, /* mov (16) r115 = 0.0 (G) */
	0x00040061, 0x75054aa0, 0x00000000, 0x00000000, /* mov (16) r117 = 0.0 (B) */
	0x00040061, 0x77054aa0, 0x00000000, 0x3F800000, /* mov (16) r119 = 1.0 (A) */
	0x80040131, 0x00000004, 0x50007144, 0x00c40000, /* send.rc r113 EOT */
}; /* 20 dwords */

#endif /* GEN12_CUBE_SHADERS_H */