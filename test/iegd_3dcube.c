/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2025 Intel Corporation
 *
 * iegd_3dcube - Render a textured rotating 3D cube on bare-metal IEGD GPU.
 *
 * GPU vertex shader applies a CPU-computed MVP matrix each frame.
 * Single 36-vertex TRILIST draw call covers all 6 cube faces.
 * Hardware D24_UNORM_X8 depth buffer with HiZ provides correct occlusion.
 * Pixel shader samples per-face JPG textures via faceIdx branching.
 *
 * Supports Prism compositor (windowed) and full-screen display modes.
 *
 * Batch buffer design (template + patch):
 *   - Full pipeline state built once as a template at startup.
 *   - Each frame: alloc BB, memcpy template, patch GPU addresses and MVP
 *     push constants, submit, free.
 */

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <libgen.h>
#include <limits.h>
#include <math.h>
#include <mqueue.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#include <iegd_ioctl.h>

#define STB_IMAGE_IMPLEMENTATION
#define STBI_NO_HDR /* drop HDR/linear paths: they pull in pow() from libm */
#define STBI_NO_LINEAR
#include "stb_image.h"
#include "iegd_tiles_helper.h"
#include "iegd_test_err.h"
#define PRISM_CLIENT_IMPLEMENTATION
#include "iegd_prism_client.h"
#include "build_render_bb.h"
#include "iegd_platform_helper.h"
#include "gen12_cube_shaders.h"

/* Platform-selected tiling, set in main() after the device opens.
 * Gen12/TGL: textures must be Tile-Y (no Tile-4 in HW); the compositor/RT uses
 * the platform default (Tile-Y on TGL, which scans out Tile-Y). */
static uint32_t g_cube_tex_tiling = IEGD_TILING_4;
static uint32_t g_cube_tex_tilemode = TILEMODE_TILE64;
static uint32_t g_cube_fb_req_tiling = IEGD_TILING_4;

struct cube_depth_platform_ops
{
	uint32_t (*depth_tiling)(void);
	uint32_t (*hiz_tiled_mode_bits)(void);
	uint32_t (*hiz_qpitch)(uint32_t depth_height);
	uint32_t (*hiz_alloc_height)(uint32_t depth_height);
};

static uint32_t cube_tgl_depth_tiling(void) { return IEGD_TILING_Y; }

static uint32_t cube_xe2_depth_tiling(void) { return IEGD_TILING_4; }

static uint32_t cube_tgl_hiz_tiled_mode_bits(void) { return 0; }

static uint32_t cube_xe2_hiz_tiled_mode_bits(void) { return 3u << 22; }

static uint32_t cube_xe2_hiz_height(uint32_t depth_height) { return 8u * ((depth_height + 31) / 32); }

static const struct cube_depth_platform_ops cube_tgl_depth_ops = {
	.depth_tiling = cube_tgl_depth_tiling,
	.hiz_tiled_mode_bits = cube_tgl_hiz_tiled_mode_bits,
	.hiz_qpitch = compute_tgl_hiz_surface_qpitch,
	.hiz_alloc_height = compute_tgl_hiz_allocation_height,
};

static const struct cube_depth_platform_ops cube_xe2_depth_ops = {
	.depth_tiling = cube_xe2_depth_tiling,
	.hiz_tiled_mode_bits = cube_xe2_hiz_tiled_mode_bits,
	.hiz_qpitch = cube_xe2_hiz_height,
	.hiz_alloc_height = cube_xe2_hiz_height,
};

static const struct cube_depth_platform_ops *g_cube_depth_ops = &cube_xe2_depth_ops;

/* ══════════════════════════════════════════════════════════════════════
 *  HW constants unique to 3D cube (PTL / Xe2)
 *
 *  Common GPU constants are provided by build_render_bb.h.
 * ══════════════════════════════════════════════════════════════════════ */

/* Xe2 URB allocation commands (3 DW) */
#define GENXE2_3DSTATE_URB_ALLOC_VS (GEN4_3D(3, 0, 0x58) | 1)
#define GENXE2_3DSTATE_URB_ALLOC_HS (GEN4_3D(3, 0, 0x59) | 1)
#define GENXE2_3DSTATE_URB_ALLOC_DS (GEN4_3D(3, 0, 0x5A) | 1)
#define GENXE2_3DSTATE_URB_ALLOC_GS (GEN4_3D(3, 0, 0x5B) | 1)

#define GENXE2_3DSTATE_CONSTANT_ALL GEN4_3D(3, 0, 0x6D)
#define CONST_ALL_ALL (0x1Fu << 8)

/* Gen12 per-stage push constant command (11 DW: cmd + 2 read-length + 4x64-bit bufs) */
#define GEN7_3DSTATE_CONSTANT_VS GEN4_3D(3, 0, 0x15)

/* Gen12 depth clear value command (3 DW) */
#define GEN7_3DSTATE_CLEAR_PARAMS GEN4_3D(3, 0, 0x04)

#define GEN8_3DSTATE_VF_SGVS GEN4_3D(3, 0, 0x4A)
#define GEN8_3DSTATE_VFG GEN4_3D(3, 0, 0x57)

#define GEN8_3DSTATE_PS_NONPERSPECTIVE_PIXEL_BARYCENTRIC (1u << 12)

#define VB0_MOCS_SHIFT 16
#define VB0_L3_BYPASS_DISABLE (1u << 25)

#define SURFACEFORMAT_R32G32B32_FLOAT 0x040
#define SURFACEFORMAT_R32_FLOAT 0x0D8

#define _3DPRIM_TRILIST 4

/* Additional PIPE_CONTROL bits not in build_render_bb.h */
#define PIPE_CONTROL_DEPTH_CACHE_FLUSH (1u << 0)
#define PIPE_CONTROL_DEPTH_STALL (1u << 13)
#define PIPE_CONTROL_INSTR_CACHE_INVALIDATE (1u << 9)
#define PIPE_CONTROL_STATE_CACHE_INVALIDATE (1u << 2)

#define DEPTH_FORMAT_D32_FLOAT 1
#define DEPTH_FORMAT_D24_UNORM_X8 3

#define CLEAR_VERTEX_SIZE 12

/* ══════════════════════════════════════════════════════════════════════
 *  Shader kernels
 * ══════════════════════════════════════════════════════════════════════ */

/* Black solid-color PS for clear (SIMD16) — differs from build_render_bb.h default (red). */
static const uint32_t ps_clear_black_kernel[] = {
	0x80100061, 0x0c054220, 0x00000000, 0x00000000, /* mov(16) r12 0.0 (R) */
	0x80100061, 0x0d054220, 0x00000000, 0x00000000, /* mov(16) r13 0.0 (G) */
	0x80100061, 0x0e054220, 0x00000000, 0x00000000, /* mov(16) r14 0.0 (B) */
	0x80100061, 0x0f054220, 0x00000000, 0x3F800000, /* mov(16) r15 1.0 (A) */
	0x8010c031, 0x00000004, 0x58000c24, 0x00c40000, /* sendc rt_write */
};

/* Xe2 texture-sampling PS (SIMD32): uses faceIdx to branch and sample from 6 textures.
 * BT layout: bt[0]=RT, bt[1..6]=face textures. Uses 6 samplers.
 * Input: g6 = plane equation coefficients, g6.12 = faceIdx (int), barycentrics in g2-g5.
 * Output: sampled color → RT write to bt[0]. 236 DWORDs = 944 bytes. */
/* clang-format off */
static const uint32_t xe2_texture_kernel[] = {
	0x28100061, 0x00100211, 0x28100061, 0x00100412, 0x28100061, 0x00100307, 0x28100061, 0x00100508,
	0x80000061, 0x31010110, 0x000000f4, 0x00000000, 0x80000061, 0x31090110, 0x000001f4, 0x00000000,
	0x00140070, 0x00018660, 0x160006c4, 0x00000000, 0x04140022, 0x0001c060, 0x00000330, 0x00000090,
	0x80000901, 0x00000000, 0x00000000, 0x00000000, 0x0014005b, 0x000402a0, 0x02020604, 0x07050624,
	0x0014005b, 0x040402a0, 0x02020634, 0x07050654, 0x80001201, 0x00000000, 0x00000000, 0x00000000,
	0x0014005b, 0x02040aa8, 0x02020005, 0x11050614, 0x0014125b, 0x00040aa8, 0x02020405, 0x11050644,
	0x00162031, 0x09440000, 0x20020214, 0x01000014, 0x00140024, 0x0001c060, 0x000002b0, 0x000002b0,
	0x00140070, 0x00018660, 0x160006c4, 0x00000001, 0x04140022, 0x0001c060, 0x00000280, 0x000000c0,
	0x8000a001, 0x00000000, 0x00000000, 0x00000000, 0x80000901, 0x00000000, 0x00000000, 0x00000000,
	0x0014005b, 0x000402a0, 0x02020604, 0x07050624, 0x0014005b, 0x040402a0, 0x02020634, 0x07050654,
	0x8000a001, 0x00000000, 0x00000000, 0x00000000, 0x80001201, 0x00000000, 0x00000000, 0x00000000,
	0x0014005b, 0x02040aa8, 0x02020005, 0x11050614, 0x0014125b, 0x00040aa8, 0x02020405, 0x11050644,
	0x80001101, 0x00000000, 0x00000000, 0x00000000, 0x0014c031, 0x09440000, 0x22040214, 0x01000014,
	0x00140024, 0x0001c060, 0x000001d0, 0x000001d0, 0x8000a001, 0x00000000, 0x00000000, 0x00000000,
	0x80000901, 0x00000000, 0x00000000, 0x00000000, 0x0014005b, 0x000402a0, 0x02020604, 0x07050624,
	0x0014005b, 0x040402a0, 0x02020634, 0x07050654, 0x00140070, 0x00018660, 0x160006c4, 0x00000002,
	0x8000a001, 0x00000000, 0x00000000, 0x00000000, 0x80001201, 0x00000000, 0x00000000, 0x00000000,
	0x0014005b, 0x02040aa8, 0x02020005, 0x11050614, 0x0014125b, 0x00040aa8, 0x02020405, 0x11050644,
	0x04140022, 0x0001c060, 0x00000120, 0x00000040, 0x80001101, 0x00000000, 0x00000000, 0x00000000,
	0x0014c031, 0x09440000, 0x24060214, 0x01000014, 0x00140024, 0x0001c060, 0x000000f0, 0x000000f0,
	0x00140070, 0x00018660, 0x160006c4, 0x00000003, 0x04140022, 0x0001c060, 0x000000c0, 0x00000040,
	0x80001101, 0x00000000, 0x00000000, 0x00000000, 0x0014c031, 0x09440000, 0x26080214, 0x01000014,
	0x00140024, 0x0001c060, 0x00000090, 0x00000090, 0x00140070, 0x00018660, 0x160006c4, 0x00000004,
	0x04140022, 0x0001c060, 0x00000060, 0x00000040, 0x80001101, 0x00000000, 0x00000000, 0x00000000,
	0x0014c031, 0x09440000, 0x280a0214, 0x01000014, 0x00140024, 0x0001c060, 0x00000030, 0x00000030,
	0x80001101, 0x00000000, 0x00000000, 0x00000000, 0x0014c031, 0x09440000, 0x2a0c0214, 0x01000014,
	0x00140025, 0x00004600, 0x00000000, 0x00000010, 0x00140025, 0x00004600, 0x00000000, 0x00000010,
	0x00140025, 0x00004600, 0x00000000, 0x00000010, 0x00140025, 0x00004600, 0x00000000, 0x00000010,
	0x00140025, 0x00004600, 0x00000000, 0x00000010, 0x80008001, 0x00000000, 0x00000000, 0x00000000,
	0x00140032, 0x00000004, 0x52000944, 0x00c40000,
};
/* clang-format on */

/* Xe2 MVP vertex shader (SIMD8): transforms pos by MVP push constants, passes UV through.
 * Input: g2 = push constants (MVP 4x4), g3 = pos.y, g4 = pos.x, g5 = pos.z
 * Output: clip XYZW to URB position, UV passthrough to URB varying */
/* clang-format off */
static const uint32_t xe2_vs_kernel[] = {
	0x20800041, 0x04040200, 0x00100041, 0x06050aa0, 0x0a000254, 0x00460405, 0x20800041, 0x040c0209,
	0x00100041, 0x0a050aa0, 0x0a000274, 0x00460405, 0x30000040, 0x3f000b0c, 0x0010155b, 0x04040aa8,
	0x0a0a0005, 0x02040305, 0x00101240, 0x0b058220, 0x02460105, 0x00000010, 0x0010155b, 0x00040aa8,
	0x0a0a0605, 0x02140305, 0x0010155b, 0x06040aa8, 0x0a0a0905, 0x02240305, 0x0010155b, 0x09040aa8,
	0x0a0a0a05, 0x02340305, 0x00101161, 0x0a050a60, 0x00460c05, 0x00000000, 0x0010145b, 0x03040aa8,
	0x0a0a0405, 0x02840505, 0x0010145b, 0x04040aa8, 0x0a0a0005, 0x02940505, 0x0010145b, 0x00040aa8,
	0x0a0a0605, 0x02a40505, 0x0010145b, 0x06040aa8, 0x0a0a0905, 0x02b40505, 0x00101440, 0x05050aa0,
	0x0a460305, 0x000002c4, 0x00101440, 0x03050aa0, 0x0a460405, 0x000002d4, 0x20001440, 0x02e00004,
	0x20001440, 0x02900600, 0x80000061, 0x60014330, 0x00080700, 0x0403050b, 0x80003161, 0x60214330,
	0x00000000, 0x00000000, 0x80000901, 0x00000000, 0x00000000, 0x00000000, 0x0010c031, 0x00000000,
	0x6a086048, 0x00900000, 0x0010a040, 0x00058220, 0x02460105, 0x00000030, 0x8000a061, 0x60014330,
	0x00000000, 0x00000a00, 0x80000901, 0x00000000, 0x00000000, 0x00000000, 0x00100031, 0x00000004,
	0x6a086028, 0x008c0000,
};
/* clang-format on */

/* ══════════════════════════════════════════════════════════════════════
 *  Constants
 * ══════════════════════════════════════════════════════════════════════ */

#define BB_SIZE (64 * 1024)
#define DEFAULT_WIN_X 0
#define DEFAULT_WIN_Y 0
#define DEFAULT_WIN_W 500
#define DEFAULT_WIN_H 500
#define NUM_FACES 6
#define VERTS_PER_FACE 6					   /* 2 triangles per face */
#define NUM_VERTS (NUM_FACES * VERTS_PER_FACE) /* 36 */
#define CUBE_VERTEX_SIZE 24					   /* 3 floats pos + 2 floats UV + 1 float faceIdx = 24 bytes */

static atomic_int g_quit = 0;

struct local_fb_info
{
	uint32_t width;
	uint32_t height;
	uint32_t stride;
	uint32_t size;
	uint32_t tiling;
	uint32_t handle;
	uint64_t gpu_addr;
};
static void quit_handler(int sig)
{
	(void)sig;
	g_quit = 1;
}

/* Texture info for each face */
struct texture_info
{
	uint32_t width;
	uint32_t height;
	uint32_t stride; /* Tile-4 aligned stride in bytes */
	uint8_t *pixels; /* BGRA8888 */
};

/**
 * load_textures - Load up to 6 JPG textures from the executable's directory.
 * @exe_path: argv[0] path used to locate the texture directory
 * @textures: Output array of texture descriptors (populated on return)
 *
 * Loads .jpg files, converts RGBA to BGRA,
 * and computes Tile-4 stride. Returns the number of textures loaded (0-6).
 */
static int load_textures(const char *exe_path, struct texture_info textures[6])
{
	char dir[PATH_MAX];

	/* Resolve via /proc/self/exe first; fall back to argv[0] */
	ssize_t len = readlink("/proc/self/exe", dir, sizeof(dir) - 1);
	if (len > 0) {
		dir[len] = '\0';
	} else {
		(void)iegd_test_copy_cstr_bounded(dir, sizeof(dir), exe_path);
	}
	char *d = dirname(dir); // NOLINT(concurrency-mt-unsafe)

	DIR *dp = opendir(d);
	if (!dp) {
		(void)dprintf(STDERR_FILENO, "ERROR: opendir(%s): %s\n", d, IEGD_TEST_STRERR(errno));
		return 0;
	}

	int count = 0;
	struct dirent *ent = NULL;
	while ((ent = readdir(dp)) != NULL && count < 6) { // NOLINT(concurrency-mt-unsafe)
		size_t len = strlen(ent->d_name);
		if (len < 5) {
			continue;
		}
		const char *ext3 = ent->d_name + len - 4;
		const char *ext4 = (len >= 6) ? ent->d_name + len - 5 : "";
		if (strcasecmp(ext3, ".jpg") != 0 && strcasecmp(ext4, ".jpeg") != 0) {
			continue;
		}

		char path[PATH_MAX];
		if (iegd_test_join_path_bounded(path, sizeof(path), d, ent->d_name) < 0) {
			continue;
		}

		int w = 0, h = 0, ch = 0;
		uint8_t *rgb = stbi_load(path, &w, &h, &ch, 4); /* force RGBA */
		if (!rgb) {
			(void)dprintf(STDERR_FILENO, "WARNING: failed to load %s\n", path);
			continue;
		}
		if (w <= 0 || h <= 0) {
			stbi_image_free(rgb);
			continue;
		}

		/* Convert RGBA → BGRA in-place */
		for (size_t i = 0; i < (size_t)w * (size_t)h; i++) {
			uint8_t tmp = rgb[i * 4 + 0];
			rgb[i * 4 + 0] = rgb[i * 4 + 2];
			rgb[i * 4 + 2] = tmp;
		}

		textures[count].width = (uint32_t)w;
		textures[count].height = (uint32_t)h;
		textures[count].stride = compute_stride((uint32_t)w, g_cube_tex_tiling);
		textures[count].pixels = rgb;
		printf("  texture[%d]: %s %dx%d\n", count, ent->d_name, w, h);
		count++;
	}
	closedir(dp);
	return count;
}

/* ══════════════════════════════════════════════════════════════════════
 *  Helpers
 * ══════════════════════════════════════════════════════════════════════ */

/* ══════════════════════════════════════════════════════════════════════
 *  Matrix math (column-major)
 * ══════════════════════════════════════════════════════════════════════ */

/* Local libm-free trig/sqrt (visual-only MVP math). Avoids linking libm.so,
 * whose symbol versions can exceed the target's glibc. sqrt uses the hardware
 * instruction; sin/cos reduce in double precision to [-PI/2,PI/2] before a degree-9 Taylor. */
static float lm_sqrtf(float x)
{
	if (x <= 0.0f) {
		return 0.0f;
	}
	union
	{
		float f;
		uint32_t i;
	} u = {x};
	u.i = (u.i >> 1) + 0x1fc00000u; /* bit-hack initial estimate */
	float g = u.f;
	for (int i = 0; i < 4; i++) {
		g = 0.5f * (g + x / g); /* Newton-Raphson */
	}
	return g;
}

static float lm_sinf(double x)
{
	const double PI = 3.14159265358979323846;
	const double HALF_PI = 1.57079632679489661923;
	const double TWO_PI = 6.28318530717958647692;
	x -= TWO_PI * (double)(long)((x / TWO_PI) + (x >= 0.0 ? 0.5 : -0.5));
	if (x > PI) {
		x -= TWO_PI;
	} else if (x < -PI) {
		x += TWO_PI;
	}
	if (x > HALF_PI) {
		x = PI - x;
	} else if (x < -HALF_PI) {
		x = -PI - x;
	}
	double x2 = x * x;
	return (float)(x * (1.0 + x2 * (-1.0 / 6 + x2 * (1.0 / 120 + x2 * (-1.0 / 5040 + x2 * (1.0 / 362880))))));
}

static float lm_cosf(double x) { return lm_sinf(x + 1.57079632679489661923); }

static float lm_tanf(double x) { return lm_sinf(x) / lm_cosf(x); }

/** mat4_identity - Set @m to the 4x4 identity matrix (column-major). */
static void mat4_identity(float *m)
{
	for (int i = 0; i < 16; i++) {
		m[i] = 0.0f;
	}
	m[0] = m[5] = m[10] = m[15] = 1.0f;
}

/** mat4_multiply - Multiply two 4x4 matrices: @out = @a × @b (column-major). */
static void mat4_multiply(float *out, const float *a, const float *b)
{
	float tmp[16];
	for (int c = 0; c < 4; c++) {
		for (int r = 0; r < 4; r++) {
			tmp[c * 4 + r] = 0.0f;
			for (int k = 0; k < 4; k++) {
				tmp[c * 4 + r] += a[k * 4 + r] * b[c * 4 + k];
			}
		}
	}
	memcpy(out, tmp, sizeof(tmp));
}

/** mat4_perspective - Build a perspective projection matrix (column-major). */
static void mat4_perspective(float *m, float fovY, float aspect, float nearZ, float farZ)
{
	float f = 1.0f / lm_tanf(fovY * 0.5f);
	for (int i = 0; i < 16; i++) {
		m[i] = 0.0f;
	}
	m[0] = f / aspect;
	m[5] = f;
	m[10] = (farZ + nearZ) / (nearZ - farZ);
	m[11] = -1.0f;
	m[14] = (2.0f * farZ * nearZ) / (nearZ - farZ);
}

/** mat4_translate - Build a translation matrix (column-major). */
static void mat4_translate(float *m, float x, float y, float z)
{
	mat4_identity(m);
	m[12] = x;
	m[13] = y;
	m[14] = z;
}

/** mat4_rotate - Build an axis-angle rotation matrix (column-major). */
static void mat4_rotate(float *m, double angle, float ax, float ay, float az)
{
	float c = lm_cosf(angle), s = lm_sinf(angle), ic = 1.0f - c;
	float len = lm_sqrtf((ax * ax) + (ay * ay) + (az * az));
	ax /= len;
	ay /= len;
	az /= len;
	mat4_identity(m);
	m[0] = (ax * ax * ic) + c;
	m[1] = (ay * ax * ic) + (az * s);
	m[2] = (az * ax * ic) - (ay * s);
	m[4] = (ax * ay * ic) - (az * s);
	m[5] = (ay * ay * ic) + c;
	m[6] = (az * ay * ic) + (ax * s);
	m[8] = (ax * az * ic) + (ay * s);
	m[9] = (ay * az * ic) - (ax * s);
	m[10] = (az * az * ic) + c;
}

/* Static interleaved VB: model-space XYZ (3 floats) + UV (2 floats) + faceIdx (1 float) per vertex, 24 bytes/vert */
/* clang-format off */
static const float cube_vb_static[NUM_VERTS * 6] = {
	/* Front (face 0) */
	-.5f,-.5f,.5f, 0,1,0,  .5f,-.5f,.5f, 1,1,0,  .5f,.5f,.5f, 1,0,0,  .5f,.5f,.5f, 1,0,0,  -.5f,.5f,.5f, 0,0,0,  -.5f,-.5f,.5f, 0,1,0,
	/* Back (face 1) */
	.5f,-.5f,-.5f, 0,1,1,  -.5f,-.5f,-.5f, 1,1,1,  -.5f,.5f,-.5f, 1,0,1,  -.5f,.5f,-.5f, 1,0,1,  .5f,.5f,-.5f, 0,0,1,  .5f,-.5f,-.5f, 0,1,1,
	/* Left (face 2) */
	-.5f,-.5f,-.5f, 0,1,2,  -.5f,-.5f,.5f, 1,1,2,  -.5f,.5f,.5f, 1,0,2,  -.5f,.5f,.5f, 1,0,2,  -.5f,.5f,-.5f, 0,0,2,  -.5f,-.5f,-.5f, 0,1,2,
	/* Right (face 3) */
	.5f,-.5f,.5f, 0,1,3,  .5f,-.5f,-.5f, 1,1,3,  .5f,.5f,-.5f, 1,0,3,  .5f,.5f,-.5f, 1,0,3,  .5f,.5f,.5f, 0,0,3,  .5f,-.5f,.5f, 0,1,3,
	/* Top (face 4) */
	-.5f,.5f,.5f, 0,1,4,  .5f,.5f,.5f, 1,1,4,  .5f,.5f,-.5f, 1,0,4,  .5f,.5f,-.5f, 1,0,4,  -.5f,.5f,-.5f, 0,0,4,  -.5f,.5f,.5f, 0,1,4,
	/* Bottom (face 5) */
	-.5f,-.5f,-.5f, 0,1,5,  .5f,-.5f,-.5f, 1,1,5,  .5f,-.5f,.5f, 1,0,5,  .5f,-.5f,.5f, 1,0,5,  -.5f,-.5f,.5f, 0,0,5,  -.5f,-.5f,-.5f, 0,1,5,
};
/* clang-format on */

/* ══════════════════════════════════════════════════════════════════════
 *  GPUVM helpers
 * ══════════════════════════════════════════════════════════════════════ */

struct gpuvm
{
	uint32_t handle;
	uint32_t size;
	uint64_t gpu;
};

/**
 * alloc_gpuvm - Allocate a GPUVM.
 * @fd:    Device file descriptor
 * @size:  Allocation size in bytes
 * @flags: IEGD_ALLOC_* flags (e.g. IEGD_ALLOC_BIND for long-lived buffers)
 *
 * Returns a heap-allocated gpuvm struct on success, NULL on failure.
 */
static struct gpuvm *alloc_gpuvm(int fd, uint32_t size, uint32_t flags)
{
	struct iegd_alloc_gpuvm a = {.size = size, .vma_alignment = 4096, .flags = flags};
	struct gpuvm *b = calloc(1, sizeof(*b));
	if (!b) {
		return NULL;
	}
	if (ioctl(fd, IEGD_IOCTL_ALLOC_GPUVM, &a) < 0) {
		free(b);
		return NULL;
	}
	b->handle = a.handle;
	b->gpu = a.gpu_addr;
	b->size = size;
	return b;
}

/** free_gpuvm - Free a GPUVM and release the handle. */
static void free_gpuvm(int fd, struct gpuvm *b)
{
	struct iegd_close_gpuvm h = {.handle = b->handle};
	ioctl(fd, IEGD_IOCTL_CLOSE_GPUVM, &h);
	free(b);
}

/**
 * map_gpuvm - mmap a GPUVM for CPU read/write access.
 * @fd: Device file descriptor
 * @b:  GPUVM to map
 *
 * Returns a writable pointer on success, NULL on failure.
 */
static void *map_gpuvm(int fd, struct gpuvm *b)
{
	void *p = mmap(NULL, b->size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)b->handle);
	return (p == MAP_FAILED) ? NULL : p;
}

/**
 * iegd_wait - Wait for a GPU submission to complete.
 * @fd:         Device file descriptor
 * @eq_id:      Exec queue ID
 * @seqno:      Sequence number to wait for
 * @timeout_ms: Timeout in milliseconds (-1 for infinite)
 *
 * Returns 0 on success, -1 on failure.
 */
static int iegd_wait(int fd, int eq_id, uint32_t seqno, int timeout_ms)
{
	struct iegd_wait_seqno wait = {
		.exec_queue_id = (uint32_t)eq_id,
		.seqno = seqno,
		.timeout_ns = (timeout_ms < 0) ? -1LL : (int64_t)timeout_ms * 1000000LL,
	};
	return ioctl(fd, IEGD_IOCTL_WAIT_SEQNO, &wait);
}

/**
 * submit_batch - Submit a batch buffer to the GPU exec queue.
 * @fd:            Device file descriptor
 * @bb:            Batch buffer GPUVM
 * @extra_handles: Additional GPUVM handles referenced by the batch
 * @extra_count:   Number of entries in @extra_handles
 * @eq_id:         Exec queue ID
 * @seqno_out:     Output: submission sequence number (may be NULL)
 *
 * Returns 0 on success, -1 on failure.
 */
static int submit_batch(int fd, struct gpuvm *bb, const uint32_t *extra_handles, uint32_t extra_count, uint32_t eq_id,
						uint32_t *seqno_out)
{
	uint32_t handles[32], count = 0;
	handles[count++] = bb->handle;
	for (uint32_t i = 0; i < extra_count && count < 32; i++) {
		uint32_t h = extra_handles[i];
		int dup = 0;
		for (uint32_t j = 0; j < count; j++) {
			if (handles[j] == h) {
				dup = 1;
				break;
			}
		}
		if (!dup) {
			handles[count++] = h;
		}
	}
	uint32_t batch_handle = bb->handle;
	struct iegd_exec_batchbuffer ex = {
		.batch_handles = (uintptr_t)&batch_handle,
		.num_batchbuffers = 1,
		.exec_queue_id = eq_id,
		.gpuvm_handles = (uintptr_t)handles,
		.gpuvm_handle_count = count,
	};
	if (ioctl(fd, IEGD_IOCTL_EXEC_BATCHBUFFER, &ex) < 0) {
		(void)dprintf(STDERR_FILENO, "ERROR: EXEC_BATCHBUFFER: %s\n", IEGD_TEST_STRERR(errno));
		return -1;
	}
	if (seqno_out) {
		*seqno_out = ex.seqno;
	}
	return 0;
}

/* ══════════════════════════════════════════════════════════════════════
 *  Batch buffer template
 * ══════════════════════════════════════════════════════════════════════ */

struct patch_table
{
	uint32_t sba_surf_lo, sba_surf_hi;
	uint32_t sba_dyn_lo, sba_dyn_hi;
	uint32_t sba_instr_lo, sba_instr_hi;
	uint32_t bt_pool_lo, bt_pool_hi;
	uint32_t clear_ss8, clear_ss9;	   /* clear DST surface state addr */
	uint32_t cube_ss8, cube_ss9;	   /* cube DST surface state addr */
	uint32_t clear_vb_lo, clear_vb_hi; /* clear VB addr */
	uint32_t cube_vb_lo, cube_vb_hi;   /* cube VB addr */
	uint32_t clear_vb_byte_off;		   /* byte offset of clear VB in BB */
	uint32_t cube_vb_byte_off;		   /* byte offset of static cube VB in BB */
	uint32_t mvp_dw_idx;			   /* dword index for MVP push constant data (16 floats) */
	uint32_t mvp_byte_off;			   /* byte offset of MVP data in BB */
	uint32_t const_vs_buf_lo;		   /* patch: 3DSTATE_CONSTANT_ALL buffer addr low */
	uint32_t const_vs_buf_hi;		   /* patch: 3DSTATE_CONSTANT_ALL buffer addr high */
	/* Texture surface state patch points (per face) */
	uint32_t tex_ss8[6], tex_ss9[6]; /* texture surface state addr fields */
	/* Depth buffer */
	uint32_t depth_ss2, depth_ss3; /* 3DSTATE_DEPTH_BUFFER addr fields */
	uint32_t hiz_ss2, hiz_ss3;	   /* 3DSTATE_HIER_DEPTH_BUFFER addr fields */
};

struct bb_ctx
{
	uint32_t *b;
	uint32_t ndw;
	uint32_t ci; /* command pointer (up) */
	uint32_t si; /* state pointer (down, in dwords) */
};

/**
 * alloc_state - Allocate aligned space from the state area (top-down).
 * @c:     Batch buffer context
 * @ndw:   Number of DWORDs to allocate
 * @align: Required byte alignment
 *
 * Returns byte offset into the batch buffer, or (uint32_t)-1 on overflow.
 */
static uint32_t alloc_state(struct bb_ctx *c, uint32_t ndw, uint32_t align)
{
	uint32_t adw = align / 4;
	if (!adw) {
		adw = 1;
	}
	uint32_t si = c->si;
	if (si < ndw) {
		return (uint32_t)-1;
	}
	si -= ndw;
	si &= ~(adw - 1);
	if (c->ci >= si) {
		return (uint32_t)-1;
	}
	c->si = si;
	return si * 4; /* byte offset */
}

#define O(v)                                                                                                           \
	do {                                                                                                               \
		c->b[c->ci++] = (v);                                                                                           \
	} while (0)

/**
 * build_template - Build a reusable batch buffer template for the 3D cube pipeline.
 * @batch:        Output buffer for the template DWORDs
 * @bsz:          Size of @batch in bytes (must be BB_SIZE)
 * @fw:           Framebuffer width in pixels
 * @fh:           Framebuffer height in pixels
 * @fs:           Framebuffer stride in bytes
 * @fb_tiling:    HW tilemode for the render target (TILEMODE_*)
 * @textures:     Array of 6 texture descriptors (may have fewer valid entries)
 * @num_textures: Number of valid textures loaded (0–6)
 * @p:            Output patch table (dword indices to patch per frame)
 *
 * Returns 0 on success, -1 on overflow.
 */
static int build_template(uint32_t *batch, uint32_t bsz, uint32_t fw, uint32_t fh, uint32_t fs, uint32_t fb_tiling,
						  const struct texture_info textures[6], int num_textures, int fb_compressed,
						  const int tex_compressed[6], struct patch_table *p)
{
	struct bb_ctx _c, *c = &_c;
	int i = 0;
	/* Gen12: the private textures, depth, HiZ and vertex buffers take the cached entry. */
	uint32_t mocs_cached = g_bb_gen12 ? GEN12_MOCS_WB : 2u;
	memset(c, 0, sizeof(*c));
	memset(p, 0, sizeof(*p));
	c->b = batch;
	c->ndw = bsz / 4;
	c->ci = 0;
	c->si = c->ndw;
	memset(batch, 0, bsz);

	/* ── State area (top-down) ── */

	uint32_t cc_off = alloc_state(c, 6, 64);
	uint32_t blend_off = alloc_state(c, 33, 64);
	/* DW0: header (zeroed = no alpha test, no independent alpha blend) */
	/* DW1..DW32: 16 RT entries × 2 dwords each */
	batch[c->si + 1] = (BLENDFACTOR_ONE << 26) | (BLENDFACTOR_ZERO << 21);
	batch[c->si + 2] = 0; /* RT0: no write disables — all RGBA channels enabled */

	uint32_t ccvp_off = alloc_state(c, 2, 32);
	batch[c->si + 0] = f2u(0.0f);
	batch[c->si + 1] = f2u(1.0f);

	uint32_t sfvp_off = alloc_state(c, 16, 64);
	{
		uint32_t s = c->si;
		batch[s + 0] = f2u((float)fw * 0.5f);  /* xscale */
		batch[s + 1] = f2u(-(float)fh * 0.5f); /* yscale */
		batch[s + 2] = f2u(0.5f);			   /* zscale */
		batch[s + 3] = f2u((float)fw * 0.5f);  /* xoffset */
		batch[s + 4] = f2u((float)fh * 0.5f);  /* yoffset */
		batch[s + 5] = f2u(0.5f);			   /* zoffset */
		batch[s + 8] = f2u(-100000.0f);
		batch[s + 9] = f2u(100000.0f);
		batch[s + 10] = f2u(-100000.0f);
		batch[s + 11] = f2u(100000.0f);
		batch[s + 12] = f2u(0.0f);
		batch[s + 13] = f2u((float)(fw - 1));
		batch[s + 14] = f2u(0.0f);
		batch[s + 15] = f2u((float)(fh - 1));
	}

	uint32_t scis_off = alloc_state(c, 2, 64);

	/* Clear PS kernel (solid black) */
	uint32_t pss_off = alloc_state(c, sizeof(ps_clear_black_kernel) / 4, 64);
	memcpy(&batch[c->si], g_bb_gen12 ? gen12_cube_clear_black_ps : ps_clear_black_kernel,
		   sizeof(ps_clear_black_kernel));

	/* Texture-sampling PS kernel (shared for all faces) */
	uint32_t tex_ps_bytes =
		g_bb_gen12 ? (uint32_t)sizeof(gen12_render_copy_kernel) : (uint32_t)sizeof(xe2_texture_kernel);
	uint32_t tex_ps_off = alloc_state(c, tex_ps_bytes / 4, 64);
	if (g_bb_gen12) {
		memcpy(&batch[c->si], gen12_render_copy_kernel, sizeof(gen12_render_copy_kernel));
	} else {
		memcpy(&batch[c->si], xe2_texture_kernel, tex_ps_bytes);
	}

	/* VS kernel (MVP transform + UV passthrough) */
	uint32_t vs_bytes = g_bb_gen12 ? (uint32_t)sizeof(gen12_cube_vs) : (uint32_t)sizeof(xe2_vs_kernel);
	uint32_t vs_off = alloc_state(c, vs_bytes / 4, 64);
	memcpy(&batch[c->si], g_bb_gen12 ? (const void *)gen12_cube_vs : (const void *)xe2_vs_kernel, vs_bytes);

	/* Sampler state: 6 identical samplers (LINEAR, CLAMP) — 6*4=24 DW, 64-byte aligned */
	uint32_t sampler_off = alloc_state(c, 24, 64);
	{
		uint32_t s = c->si;
		for (i = 0; i < 6; i++) {
			batch[s + i * 4 + 0] =
				(MAPFILTER_LINEAR << SAMPLER_SS0_MIN_FILTER_SHIFT) | (MAPFILTER_LINEAR << SAMPLER_SS0_MAG_FILTER_SHIFT);
			batch[s + i * 4 + 1] = 0;
			batch[s + i * 4 + 2] = 0;
			batch[s + i * 4 + 3] = (TEXCOORDMODE_CLAMP << 0) | (TEXCOORDMODE_CLAMP << 3) | (TEXCOORDMODE_CLAMP << 6);
		}
	}

	/* Clear pass binding table + surface state */
	uint32_t cbt_off = alloc_state(c, 8, 32);
	uint32_t cbt_si = c->si;

	uint32_t css_off = alloc_state(c, 16, 64);
	{
		uint32_t s = c->si;
		batch[s + 0] = ((uint32_t)SURFACE_2D << 29) | (SURFACEFORMAT_B8G8R8A8_UNORM << 18) | (1u << 16) | (1u << 14) |
					   (fb_tiling << 12);
		if (g_bb_gen12) {
			batch[s + 1] = GEN12_MOCS_UC << 24; /* RT is a scanout or Prism shared buffer */
		} else if (fb_compressed) {
			batch[s + 1] = (2u << 24); /* MOCS value 2 = Xe2 entry 1 */
		}
		batch[s + 2] = ((fh - 1) << 16) | (fw - 1);
		batch[s + 3] = fs - 1;
		if (fb_tiling == TILEMODE_TILE64) {
			batch[s + 5] = (0xFu << 8); /* Mip Tail Start LOD = 15 (no mip tail) */
		}
		batch[s + 7] = (4u << 25) | (5u << 22) | (6u << 19) | (7u << 16);
		if (fb_compressed) {
			batch[s + 12] = CMF_R8_G8_B8_A8; /* UNIFIED_COMPRESSION_FORMAT (Xe3) */
		}
		p->clear_ss8 = s + 8;
		p->clear_ss9 = s + 9;
	}
	batch[cbt_si] = css_off;

	/* Cube pass: RT surface state (same format, shared across all faces) */
	uint32_t xss_off = alloc_state(c, 16, 64);
	{
		uint32_t s = c->si;
		batch[s + 0] = ((uint32_t)SURFACE_2D << 29) | (SURFACEFORMAT_B8G8R8A8_UNORM << 18) | (1u << 16) | (1u << 14) |
					   (fb_tiling << 12);
		if (g_bb_gen12) {
			batch[s + 1] = GEN12_MOCS_UC << 24; /* RT is a scanout or Prism shared buffer */
		} else if (fb_compressed) {
			batch[s + 1] = (2u << 24); /* MOCS value 2 = Xe2 entry 1 */
		}
		batch[s + 2] = ((fh - 1) << 16) | (fw - 1);
		batch[s + 3] = fs - 1;
		if (fb_tiling == TILEMODE_TILE64) {
			batch[s + 5] = (0xFu << 8); /* Mip Tail Start LOD = 15 (no mip tail) */
		}
		batch[s + 7] = (4u << 25) | (5u << 22) | (6u << 19) | (7u << 16);
		if (fb_compressed) {
			batch[s + 12] = CMF_R8_G8_B8_A8; /* UNIFIED_COMPRESSION_FORMAT (Xe3) */
		}
		p->cube_ss8 = c->si + 8;
		p->cube_ss9 = c->si + 9;
	}

	/* Per-face texture surface states (6 x 16 DW, 64-byte aligned) */
	uint32_t tex_ss_off[6];
	for (i = 0; i < 6; i++) {
		int ti = (i < num_textures) ? i : (i % (num_textures > 0 ? num_textures : 1));
		tex_ss_off[i] = alloc_state(c, 16, 64);
		uint32_t s = c->si;
		if (num_textures > 0) {
			if (g_bb_gen12) {
				/* Gen12/TGL: plain 2D Tile-Y texture (no Tile-4, no cube array). */
				batch[s + 0] = (SURFACE_2D << 29) | (SURFACEFORMAT_B8G8R8A8_UNORM << 18) | (1u << 16) | /* VALIGN_4 */
							   (3u << 14) |																/* HALIGN_16 */
							   (g_cube_tex_tilemode << 12);												/* Tile-Y */
			} else {
				batch[s + 0] = (SURFACE_2D << 29) | (1u << 28) |				   /* Surface Array */
							   (SURFACEFORMAT_B8G8R8A8_UNORM << 18) | (1u << 16) | /* VALIGN_4 */
							   (3u << 14) |										   /* HALIGN_128 */
							   (TILEMODE_TILE64 << 12) |						   /* Tile-4 */
							   0x3Fu;											   /* Cube Face Enable (all) */
			}
			batch[s + 1] = (mocs_cached << 24) |			/* MOCS */
						   ((textures[ti].height + 3) / 4); /* QPitch (height/VALIGN) */
			batch[s + 2] = ((textures[ti].height - 1) << 16) | (textures[ti].width - 1);
			batch[s + 3] = textures[ti].stride - 1;
			batch[s + 5] = (2u << 16) | (1u << 8); /* L1 Cache Control=2 (WB), Mip Tail Start LOD=1 */
			batch[s + 7] = (4u << 25) | (5u << 22) | (6u << 19) | (7u << 16);
			if (tex_compressed && tex_compressed[ti]) {
				batch[s + 12] = CMF_R8_G8_B8_A8; /* UNIFIED_COMPRESSION_FORMAT (Xe3) */
			}
		}
		p->tex_ss8[i] = s + 8;
		p->tex_ss9[i] = s + 9;
	}

	/* Per-face tables let Gen12 use its UV-only, single-texture pixel shader. */
	uint32_t cube_bt_off[6] = {0};
	for (i = 0; i < (g_bb_gen12 ? 6u : 1u); i++) {
		cube_bt_off[i] = alloc_state(c, 8, 32);
		uint32_t s = c->si;
		batch[s] = xss_off;
		if (g_bb_gen12) {
			batch[s + 1] = tex_ss_off[i];
		} else {
			for (uint32_t face = 0; face < 6; face++) {
				batch[s + 1 + face] = tex_ss_off[face];
			}
		}
	}

	uint32_t cvb_off = alloc_state(c, 9, 8);
	p->clear_vb_byte_off = cvb_off;
	{
		uint32_t s = c->si;
		batch[s + 0] = 0;
		batch[s + 1] = 0;
		batch[s + 2] = 0;
		batch[s + 3] = (uint32_t)(uint16_t)fw;
		batch[s + 4] = 0;
		batch[s + 5] = 0;
		batch[s + 6] = ((uint32_t)(uint16_t)fh << 16) | (uint32_t)(uint16_t)fw;
		batch[s + 7] = 0;
		batch[s + 8] = 0;
	}

	/* Static cube VB: 36 verts * 6 floats (XYZ + UV + faceIdx) = 216 DWs = 864 bytes */
	uint32_t cubevb_off = alloc_state(c, NUM_VERTS * 6, 8);
	p->cube_vb_byte_off = cubevb_off;
	memcpy(&batch[c->si], cube_vb_static, sizeof(cube_vb_static));

	/* MVP push constant buffer: 16 floats = 64 bytes (must be 64-byte aligned) */
	uint32_t mvp_off = alloc_state(c, 16, 64);
	p->mvp_byte_off = mvp_off;
	p->mvp_dw_idx = c->si;

	if (cc_off == (uint32_t)-1 || blend_off == (uint32_t)-1 || ccvp_off == (uint32_t)-1 || sfvp_off == (uint32_t)-1 ||
		scis_off == (uint32_t)-1 || pss_off == (uint32_t)-1 || tex_ps_off == (uint32_t)-1 || vs_off == (uint32_t)-1 ||
		sampler_off == (uint32_t)-1 || cbt_off == (uint32_t)-1 || css_off == (uint32_t)-1 || xss_off == (uint32_t)-1 ||
		cube_bt_off[0] == (uint32_t)-1 ||
		(g_bb_gen12 &&
		 (cube_bt_off[1] == (uint32_t)-1 || cube_bt_off[2] == (uint32_t)-1 || cube_bt_off[3] == (uint32_t)-1 ||
		  cube_bt_off[4] == (uint32_t)-1 || cube_bt_off[5] == (uint32_t)-1)) ||
		cvb_off == (uint32_t)-1 || cubevb_off == (uint32_t)-1 || mvp_off == (uint32_t)-1 ||
		tex_ss_off[0] == (uint32_t)-1 || tex_ss_off[1] == (uint32_t)-1 || tex_ss_off[2] == (uint32_t)-1 ||
		tex_ss_off[3] == (uint32_t)-1 || tex_ss_off[4] == (uint32_t)-1 || tex_ss_off[5] == (uint32_t)-1) {
		return -1;
	}

	/* ── Commands (bottom-up) ── */

	O(G4X_PIPELINE_SELECT | PIPELINE_SELECT_3D | GEN9_PIPELINE_SELECTION_MASK);

	O(GEN4_STATE_SIP | (3 - 2));
	O(0);
	O(0);

	O(GEN7_3DSTATE_PUSH_CONSTANT_ALLOC_VS);
	O(0x00000006);
	O(GEN8_3DSTATE_PUSH_CONSTANT_ALLOC_HS);
	O(0x00060006);
	O(GEN8_3DSTATE_PUSH_CONSTANT_ALLOC_DS);
	O(0x000c0006);
	O(GEN8_3DSTATE_PUSH_CONSTANT_ALLOC_GS);
	O(0x00120006);
	O(GEN7_3DSTATE_PUSH_CONSTANT_ALLOC_PS);
	O(0x00180008);

	/* STATE_BASE_ADDRESS (22 dw) */
	O(GEN4_STATE_BASE_ADDRESS | 20);
	O(BASE_ADDRESS_MODIFY);
	O(0);
	O(BASE_ADDRESS_MODIFY);
	p->sba_surf_lo = c->ci;
	O(BASE_ADDRESS_MODIFY);
	p->sba_surf_hi = c->ci;
	O(0);
	p->sba_dyn_lo = c->ci;
	O(BASE_ADDRESS_MODIFY);
	p->sba_dyn_hi = c->ci;
	O(0);
	O(0);
	O(0);
	p->sba_instr_lo = c->ci;
	O(BASE_ADDRESS_MODIFY);
	p->sba_instr_hi = c->ci;
	O(0);
	O(0xfffff000 | 1);
	O((bsz & 0xfffff000) | 1);
	O(0xfffff000 | 1);
	O((bsz & 0xfffff000) | 1);
	O(0);
	O(0);
	O(0);
	O(0);
	O(0);
	O(0);

	/* Binding table pool */
	O(GEN4_3DSTATE_BINDING_TABLE_POOL_ALLOC | 2);
	p->bt_pool_lo = c->ci;
	O(0);
	p->bt_pool_hi = c->ci;
	O(0);
	O(bsz & 0xfffff000);

	/* Viewports */
	O(GEN7_3DSTATE_VIEWPORT_STATE_POINTERS_CC);
	O(ccvp_off);
	O(GEN8_3DSTATE_VIEWPORT_STATE_POINTERS_SF_CLIP);
	O(sfvp_off);

	if (g_bb_gen12) {
		uint32_t vs_entries = 64, vs_size = 2, vs_start = 4;
		O(GEN7_3DSTATE_URB_VS);
		O(vs_entries | ((vs_size - 1) << 16) | (vs_start << 25));
		O(GEN7_3DSTATE_URB_GS);
		O(vs_start << 25);
		O(GEN7_3DSTATE_URB_HS);
		O(vs_start << 25);
		O(GEN7_3DSTATE_URB_DS);
		O(vs_start << 25);
	} else {
		O(GENXE2_3DSTATE_URB_ALLOC_VS);
		O(0x00801000);
		O(0x17001700u);
		O(GENXE2_3DSTATE_URB_ALLOC_HS);
		O(0x00801000);
		O(0x00000000);
		O(GENXE2_3DSTATE_URB_ALLOC_DS);
		O(0x00801000);
		O(0x00000000);
		O(GENXE2_3DSTATE_URB_ALLOC_GS);
		O(0x00801000);
		O(0x00000000);
	}

	O(GEN7_3DSTATE_BLEND_STATE_POINTERS);
	O(blend_off | 1);
	O(GEN6_3DSTATE_CC_STATE_POINTERS);
	O(cc_off | 1);

	O(GEN8_3DSTATE_MULTISAMPLE);
	O(0);
	O(GEN6_3DSTATE_SAMPLE_MASK);
	O(0xFFFF);

	O(GEN8_3DSTATE_WM_HZ_OP | (g_bb_gen12 ? (5 - 2) : (6 - 2)));
	for (i = 0; i < (g_bb_gen12 ? 4 : 5); i++) {
		O(0);
	}

	/* Null HS */
	O(GEN7_3DSTATE_CONSTANT_HS | (11 - 2));
	for (i = 0; i < 10; i++) {
		O(0);
	}
	O(GEN7_3DSTATE_HS | (9 - 2));
	for (i = 0; i < 8; i++) {
		O(0);
	}
	O(GEN7_3DSTATE_BINDING_TABLE_POINTERS_HS);
	O(0);
	O(GEN8_3DSTATE_SAMPLER_STATE_POINTERS_HS);
	O(0);

	/* Null TE */
	O(GEN7_3DSTATE_TE | (4 - 2));
	for (i = 0; i < 3; i++) {
		O(0);
	}

	/* Null GS */
	O(GEN6_3DSTATE_CONSTANT_GS | (11 - 2));
	for (i = 0; i < 10; i++) {
		O(0);
	}
	O(GEN6_3DSTATE_GS | (10 - 2));
	for (i = 0; i < 9; i++) {
		O(0);
	}
	O(GEN7_3DSTATE_BINDING_TABLE_POINTERS_GS);
	O(0);
	O(GEN7_3DSTATE_SAMPLER_STATE_POINTERS_GS);
	O(0);

	/* Null DS */
	O(GEN7_3DSTATE_CONSTANT_DS | (11 - 2));
	for (i = 0; i < 10; i++) {
		O(0);
	}
	O(GEN7_3DSTATE_DS | (11 - 2));
	for (i = 0; i < 10; i++) {
		O(0);
	}
	O(GEN7_3DSTATE_BINDING_TABLE_POINTERS_DS);
	O(0);
	O(GEN8_3DSTATE_SAMPLER_STATE_POINTERS_DS);
	O(0);

	/* ═══ CLEAR PASS ═══ */

	if (!g_bb_gen12) {
		O(GENXE2_3DSTATE_CONSTANT_ALL | CONST_ALL_ALL);
		O(0x00000002);
	}

	O(GEN6_3DSTATE_VS | (9 - 2));
	for (i = 0; i < 8; i++) {
		O(0);
	}
	O(GEN7_3DSTATE_BINDING_TABLE_POINTERS_VS);
	O(0);
	O(GEN7_3DSTATE_SAMPLER_STATE_POINTERS_VS);
	O(0);

	O(GEN7_3DSTATE_STREAMOUT | (5 - 2));
	for (i = 0; i < 4; i++) {
		O(0);
	}

	O(GEN6_3DSTATE_CLIP | (4 - 2));
	O(0x00060400); /* Statistics Enable, Force User Clip Distance, Early Cull Enable */
	O(0x94000026); /* Clip Enable, XY Clip, Guardband, Perspective Divide, Provoking Vertex */
	O(0x0003ffe0); /* Force Zero RTA, Max Point Width */

	O(GEN7_3DSTATE_SBE | (6 - 2));
	O(GEN8_SBE_FORCE_URB_ENTRY_READ_LENGTH | GEN8_SBE_FORCE_URB_ENTRY_READ_OFFSET |
	  ((g_bb_gen12 ? 1u : 2u) << GEN7_SBE_NUM_OUTPUTS_SHIFT) | (1u << 21) | /* Attribute Swizzle Enable */
	  (1u << GEN7_SBE_URB_ENTRY_READ_LENGTH_SHIFT) | (1u << GEN8_SBE_URB_ENTRY_READ_OFFSET_SHIFT));
	O(0);
	O(g_bb_gen12 ? 0u : 0x00000002u); /* Xe2 uses constant-interpolated faceIdx. */
	O(0xffffffff); /* Active Component Format: all XYZW */
	O(0xffffffff);

	O(GEN8_3DSTATE_SBE_SWIZ | (11 - 2));
	O(0x00010000); /* attr0→src0, attr1→src1 */
	for (i = 0; i < 9; i++) {
		O(0);
	}

	O(GEN8_3DSTATE_RASTER | (5 - 2));
	O(0x00010000); /* Front-face=CCW, Cull=NONE */
	for (i = 0; i < 3; i++) {
		O(0);
	}

	O(GEN6_3DSTATE_SF | (4 - 2));
	O(0); /* Clear pass: Viewport Transform DISABLED (screen-space coords) */
	O(0);
	O(0);

	O(GEN6_3DSTATE_WM | (2 - 2));
	O(GEN8_3DSTATE_PS_PERSPECTIVE_PIXEL_BARYCENTRIC);

	O(GEN8_3DSTATE_WM_DEPTH_STENCIL | (4 - 2));
	O(0);
	O(0);
	O(0);

	/* Null depth buffer for clear pass (8 DW) */
	O(GEN7_3DSTATE_DEPTH_BUFFER | (8 - 2));
	O(0xe1000000);
	O(0);
	O(0);
	O(0);
	O(0x00000002);
	O(0);
	O(0);
	/* Hier depth (5 DW) */
	O(GEN8_3DSTATE_HIER_DEPTH_BUFFER | (5 - 2));
	for (i = 0; i < 4; i++) {
		O(0);
	}
	/* Null stencil (Gen12: 5 DW, Xe2: 8 DW) */
	O(GEN8_3DSTATE_STENCIL_BUFFER | (g_bb_gen12 ? (5 - 2) : (8 - 2)));
	O(0xe0000000);
	O(0);
	O(0);
	O(0);
	if (!g_bb_gen12) {
		O(0x00000002);
		O(0);
		O(0);
	}

	O((g_bb_gen12 ? GEN6_3DSTATE_DRAWING_RECTANGLE : GENXE2_3DSTATE_DRAWING_RECTANGLE_FAST) | (4 - 2));
	O(0);
	O(((fh - 1) << 16) | (fw - 1));
	O(0);

	O(GEN8_3DSTATE_SCISSOR_STATE_POINTERS);
	O(scis_off);

	/* Clear VEs: header zeros + R16G16 position + R32G32 attr (like build_render_bb) */
	O(GEN4_3DSTATE_VERTEX_ELEMENTS | (3 * 2 + 1 - 2));
	O(GEN6_VE0_VALID | (SURFACEFORMAT_R32G32B32A32_FLOAT << VE0_FORMAT_SHIFT));
	O((GEN4_VFCOMPONENT_STORE_0 << VE1_VFCOMPONENT_0_SHIFT) | (GEN4_VFCOMPONENT_STORE_0 << VE1_VFCOMPONENT_1_SHIFT) |
	  (GEN4_VFCOMPONENT_STORE_0 << VE1_VFCOMPONENT_2_SHIFT) |
	  (GEN4_VFCOMPONENT_STORE_1_FLT << VE1_VFCOMPONENT_3_SHIFT));
	O(GEN6_VE0_VALID | (SURFACEFORMAT_R16G16_SSCALED << VE0_FORMAT_SHIFT));
	O((GEN4_VFCOMPONENT_STORE_SRC << VE1_VFCOMPONENT_0_SHIFT) |
	  (GEN4_VFCOMPONENT_STORE_SRC << VE1_VFCOMPONENT_1_SHIFT) | (GEN4_VFCOMPONENT_STORE_0 << VE1_VFCOMPONENT_2_SHIFT) |
	  (GEN4_VFCOMPONENT_STORE_1_FLT << VE1_VFCOMPONENT_3_SHIFT));
	O(GEN6_VE0_VALID | (SURFACEFORMAT_R32G32_FLOAT << VE0_FORMAT_SHIFT) | (4 << VE0_OFFSET_SHIFT));
	O((GEN4_VFCOMPONENT_STORE_SRC << VE1_VFCOMPONENT_0_SHIFT) |
	  (GEN4_VFCOMPONENT_STORE_SRC << VE1_VFCOMPONENT_1_SHIFT) | (GEN4_VFCOMPONENT_STORE_0 << VE1_VFCOMPONENT_2_SHIFT) |
	  (GEN4_VFCOMPONENT_STORE_1_FLT << VE1_VFCOMPONENT_3_SHIFT));

	O(GEN8_3DSTATE_VF | (2 - 2));
	O(0);
	O(GEN8_3DSTATE_VF_INSTANCING | (3 - 2));
	O(0);
	O(0);
	O(GEN8_3DSTATE_VF_INSTANCING | (3 - 2));
	O(1);
	O(0);
	O(GEN8_3DSTATE_VF_INSTANCING | (3 - 2));
	O(2);
	O(0);

	/* Clear PS */
	O(GEN6_3DSTATE_CONSTANT_PS | (11 - 2));
	for (i = 0; i < 10; i++) {
		O(0);
	}
	O(GEN7_3DSTATE_PS | (12 - 2));
	O(g_bb_gen12 ? pss_off : (pss_off | 1));
	O(0);
	O(1u << 18);
	O(0);
	O(0);
	O((62u << 23) | (1u << 1));
	O((6u << 16) | (g_bb_gen12 ? 0u : (3u << 24)));
	O(0);
	O(0);
	O(0);
	O(0);

	O(GEN8_3DSTATE_PS_BLEND | (2 - 2));
	O(GEN8_PS_BLEND_HAS_WRITEABLE_RT);
	O(GEN8_3DSTATE_PS_EXTRA | (2 - 2));
	O(GEN8_PSX_PIXEL_SHADER_VALID);

	O(GEN7_3DSTATE_BINDING_TABLE_POINTERS_PS);
	O(cbt_off);
	O(GEN7_3DSTATE_SAMPLER_STATE_POINTERS_PS);
	O(0);

	O(GEN8_3DSTATE_VF_TOPOLOGY);
	O(_3DPRIM_RECTLIST);

	/* Clear VB */
	O(GEN4_3DSTATE_VERTEX_BUFFERS | (1 + 4 * 1 - 2));
	O(GEN8_VB0_BUFFER_ADDR_MOD_EN | VB0_L3_BYPASS_DISABLE | (mocs_cached << VB0_MOCS_SHIFT) |
	  (CLEAR_VERTEX_SIZE << VB0_BUFFER_PITCH_SHIFT));
	p->clear_vb_lo = c->ci;
	O(0);
	p->clear_vb_hi = c->ci;
	O(0);
	O(3 * CLEAR_VERTEX_SIZE);

	O(GEN4_3DPRIMITIVE | (7 - 2));
	O(0);
	O(3);
	O(0);
	O(1);
	O(0);
	O(0);

	/* ═══ CUBE PASS ═══ */
	/* Texture-mapped cube: shared PS kernel samples bt[1] (texture), writes bt[0] (RT).
	 * Per-face binding table switch selects different texture for each face. */

	/* Stall to complete the clear draw before changing state */
	O(GFX3_PIPE_CONTROL | (6 - 2));
	O(PIPE_CONTROL_CS_STALL | PIPE_CONTROL_RT_FLUSH | PIPE_CONTROL_DC_FLUSH);
	O(0);
	O(0);
	O(0);
	O(0);

	/* ═══ Depth buffer + HiZ for cube pass ═══ */
	{
		uint32_t depth_pitch = compute_stride(fw, g_cube_depth_ops->depth_tiling()); /* D24_UNORM_X8 depth pitch */
		uint32_t hiz_pitch = ((depth_pitch + 511) / 512) * 128;	  /* HiZ pitch formula */

		/* Real depth buffer (8 DW) — with HiZ enabled */
		O(GEN7_3DSTATE_DEPTH_BUFFER | (8 - 2));
		/* DW1: SURFTYPE_2D, DepthWriteEnable, HiZ Enable, D24_UNORM_X8, pitch */
		O((1u << 29) |						  /* Surface Type = SURFTYPE_2D */
		  (1u << 28) |						  /* Depth Write Enable */
		  (DEPTH_FORMAT_D24_UNORM_X8 << 24) | /* Format = D24_UNORM_X8_UINT (bits[26:24]) */
		  (1u << 22) |						  /* Hierarchical Depth Buffer Enable */
		  ((depth_pitch - 1) & 0x3FFFFu));	  /* Surface Pitch */
		/* DW2-3: Surface Base Address (patched at runtime) */
		p->depth_ss2 = c->ci;
		O(0);
		p->depth_ss3 = c->ci;
		O(0);
		/* DW4: Height[30:17] x Width[14:1] */
		O(((fh - 1) << 17) | ((fw - 1) << 1));
		/* DW5: MOCS */
		O(mocs_cached);
		/* DW6: Tiled Mode = TILE4, Mip Tail Start LOD=1 */
		/* DW6: Gen12 depth is implicitly Y-major (no tile field); Xe2 sets Tile4. */
		O((g_bb_gen12 ? 0u : (3u << 30)) | (1u << 26));
		/* DW7: QPitch */
		O((fh + 3) / 4);

		/* Null stencil (Gen12: 5 DW, Xe2: 8 DW) — before HIER_DEPTH. */
		O(GEN8_3DSTATE_STENCIL_BUFFER | (g_bb_gen12 ? (5 - 2) : (8 - 2)));
		O(0xe0000000); /* SURFTYPE_NULL */
		O(0);
		O(0);
		O(0);
		if (!g_bb_gen12) {
			O(0x00000002); /* MOCS=2 */
			O(0);
			O(0);
		}

		/* Real HiZ buffer (5 DW) */
		O(GEN8_3DSTATE_HIER_DEPTH_BUFFER | (5 - 2));
		/* DW1: pitch, platform tiling, MOCS. */
		O(g_cube_depth_ops->hiz_tiled_mode_bits() | (mocs_cached << 25) | ((hiz_pitch - 1) & 0x3FFFFu));
		/* DW2-3: Surface Base Address (patched at runtime) */
		p->hiz_ss2 = c->ci;
		O(0);
		p->hiz_ss3 = c->ci;
		O(0);
		/* DW4: QPitch */
		O(g_cube_depth_ops->hiz_qpitch(fh));
	}

	/* ═══ HiZ fast-clear (replaces CPU depth clear) ═══ */
	if (g_bb_gen12) {
		/* Gen12 takes the depth clear value from 3DSTATE_CLEAR_PARAMS (not from
		 * a WM_HZ_OP DW), and WM_HZ_OP is 5 DW (no clear-value dword). */
		O(GEN7_3DSTATE_CLEAR_PARAMS | 1);
		O(0x3F800000); /* Depth Clear Value = 1.0 */
		O(0x00000001); /* Depth Clear Value Valid */
	}
	/* Step 1: WM_HZ_OP — enable fast clear */
	O(GEN8_3DSTATE_WM_HZ_OP | (g_bb_gen12 ? (5 - 2) : (6 - 2)));
	O((1u << 30) |		/* Full Surface Depth and Stencil Clear */
	  (1u << 25));		/* Depth Buffer Clear Enable */
	O(0);				/* Clear Rectangle Min: (0, 0) */
	O((fh << 16) | fw); /* Clear Rectangle Max: (width, height) */
	O(0x0000FFFF);		/* Sample Mask = 0xFFFF */
	if (!g_bb_gen12) {
		O(0x3F800000); /* Xe2: Depth Clear Value = 1.0f (Gen12 uses CLEAR_PARAMS) */
	}

	/* Step 2: PIPE_CONTROL to trigger the HZ_OP */
	O(GFX3_PIPE_CONTROL | (6 - 2));
	O(PIPE_CONTROL_CS_STALL | PIPE_CONTROL_DEPTH_STALL | PIPE_CONTROL_DEPTH_CACHE_FLUSH);
	O(0);
	O(0);
	O(0);
	O(0);

	/* Step 3: WM_HZ_OP — disable (all zeros) */
	O(GEN8_3DSTATE_WM_HZ_OP | (g_bb_gen12 ? (5 - 2) : (6 - 2)));
	O(0);
	O(0);
	O(0);
	O(0);
	if (!g_bb_gen12) {
		O(0);
	}

	/* Step 4: PIPE_CONTROL — scoreboard stall + RT flush */
	O(GFX3_PIPE_CONTROL | (6 - 2));
	O(PIPE_CONTROL_RT_FLUSH | (1u << 1)); /* RT flush + Stall At Pixel Scoreboard */
	O(0);
	O(0);
	O(0);
	O(0);

	/* Depth test LESS with write — proper depth occlusion */
	/* Reference DW1=0x00100143: DepthWriteEnable(bit20), DepthTestEnable(bit1),
	   DepthTestFunction=LESS(2), StencilTestFunction=NEVER(1) */
	O(GEN8_3DSTATE_WM_DEPTH_STENCIL | (4 - 2));
	O(0x00100143u); /* DepthWrite + DepthTest LESS */
	O(0);
	O(0);

	/* Switch topology to TRILIST */
	O(GEN8_3DSTATE_VF_TOPOLOGY);
	O(_3DPRIM_TRILIST);

	/* Re-emit SF for cube pass: enable viewport transform */
	O(GEN6_3DSTATE_SF | (4 - 2));
	O(0x00080402); /* Viewport Transform Enable, Statistics Enable, Line Width=1.0 */
	O(0);
	O(0x4c004808); /* Point Width=1.0 (State), Provoking Vertex settings */

	/* Texture PS: Xe2 branches on faceIdx; Gen12 samples one face per draw. */
	O(GEN6_3DSTATE_CONSTANT_PS | (11 - 2));
	for (i = 0; i < 10; i++) {
		O(0);
	}
	O(GEN7_3DSTATE_PS | (12 - 2));
	if (g_bb_gen12) {
		/* Gen12: UV-only single-texture copy shader, dispatched once per face. */
		O(tex_ps_off); /* DW1: Kernel Start Pointer 0 */
		O(0);		   /* DW2 */
		O((1u << GEN6_3DSTATE_WM_SAMPLER_COUNT_SHIFT) | (2u << GEN6_3DSTATE_WM_BINDING_TABLE_ENTRY_COUNT_SHIFT));
		O(0); /* DW4 */
		O(0); /* DW5 */
		O((62u << GEN8_3DSTATE_PS_MAX_THREADS_SHIFT) | GEN6_3DSTATE_WM_16_DISPATCH_ENABLE);
		O(6u << GEN6_3DSTATE_WM_DISPATCH_START_GRF_0_SHIFT);
		O(0); /* DW8 */
		O(0); /* DW9 */
		O(0); /* DW10 */
		O(0); /* DW11 */
	} else {
		O(0); /* DW1: no kernel0 (SIMD32 only via kernel1) */
		O(0); /* DW2 */
		O((1u << 30) | (2u << GEN6_3DSTATE_WM_SAMPLER_COUNT_SHIFT) |
		  (7u << GEN6_3DSTATE_WM_BINDING_TABLE_ENTRY_COUNT_SHIFT)); /* VME=1, 6 samplers, 7 BT entries */
		O(0);														/* DW4: scratch */
		O(0);														/* DW5 */
		O(127u << GEN8_3DSTATE_PS_MAX_THREADS_SHIFT);				/* DW6: max threads=127, no SIMD16 */
		O(6u << 8);		   /* DW7: Dispatch GRF Start Register for kernel1 = 6 */
		O(tex_ps_off | 3); /* DW8: Kernel1 Start Pointer + Enable(bit0) + SIMD32(bit1) */
		O(0);			   /* DW9 */
		O(0);			   /* DW10 */
		O(0);			   /* DW11 */
	}

	O(GEN8_3DSTATE_PS_BLEND | (2 - 2));
	O(GEN8_PS_BLEND_HAS_WRITEABLE_RT);
	O(GEN8_3DSTATE_PS_EXTRA | (2 - 2));
	O(GEN8_PSX_PIXEL_SHADER_VALID | (g_bb_gen12 ? GEN8_PSX_ATTRIBUTE_ENABLE : 0));

	O(GEN7_3DSTATE_BINDING_TABLE_POINTERS_PS);
	O(cube_bt_off[0]);

	O(GEN7_3DSTATE_SAMPLER_STATE_POINTERS_PS);
	O(sampler_off);

	/* ═══ VS push constants: MVP matrix ═══ */
	if (g_bb_gen12) {
		/* Gen12 delivers VS push constants via 3DSTATE_CONSTANT_VS, not
		 * CONSTANT_ALL. mesa places the MVP in constant buffer slot 3
		 * (Read Length[3]=2 = 16 floats); buffers 0..2 unused. */
		O(GEN7_3DSTATE_CONSTANT_VS | (4u << 8) | 9); /* MOCS=4, DWord Length=9 */
		O(0);										 /* Read Length[0],[1] */
		O(0x00020000);								 /* Read Length[3]=2 */
		O(0);										 /* Buffer[0] lo */
		O(0);										 /* Buffer[0] hi */
		O(0);										 /* Buffer[1] lo */
		O(0);										 /* Buffer[1] hi */
		O(0);										 /* Buffer[2] lo */
		O(0);										 /* Buffer[2] hi */
		p->const_vs_buf_lo = c->ci;
		O(0); /* Buffer[3] lo = MVP addr, patched at runtime */
		p->const_vs_buf_hi = c->ci;
		O(0); /* Buffer[3] hi, patched at runtime */
	} else {
		O(GENXE2_3DSTATE_CONSTANT_ALL | (1u << 8) | 2); /* VS only, DWord Length=2 */
		O(0x00010002);									/* Pointer Buffer Mask=1, MOCS=2 */
		p->const_vs_buf_lo = c->ci;
		O(2); /* Read Length=2 in bits[4:0], addr_low patched at runtime */
		p->const_vs_buf_hi = c->ci;
		O(0); /* addr_high patched at runtime */
	}

	/* Clear PS constants (no PS push constants for cube pass) */
	if (g_bb_gen12) {
		O(GEN6_3DSTATE_CONSTANT_PS | (11 - 2));
		for (i = 0; i < 10; i++) {
			O(0);
		}
	} else {
		O(GENXE2_3DSTATE_CONSTANT_ALL | (1u << 12)); /* PS only, DWord Length=0 */
		O(0x00000002);								 /* MOCS=2, Pointer Buffer Mask=0 */
	}

	/* ═══ Enable VS: MVP transform + UV passthrough ═══ */
	O(GEN6_3DSTATE_VS | (9 - 2));
	O(vs_off); /* Kernel Start Pointer (64-byte aligned) */
	O(0);
	O(0x00040000); /* Binding Table Entry Count=1 */
	O(0);
	O(0);
	O(0x00201000); /* URB Read Offset=0, URB Read Length=2, Dispatch GRF Start=2 */
	O(g_bb_gen12 ? 0x88400405u : 0x88400401u); /* Enable, Statistics; Gen12 adds SIMD8 Dispatch Enable */
	O(0);

	O(GEN7_3DSTATE_BINDING_TABLE_POINTERS_VS);
	O(0); /* VS BT not used (no surface reads in VS) */

	/* Cube VEs: match reference VS register layout (no header VE0) */
	O(GEN4_3DSTATE_VERTEX_ELEMENTS | (3 * 2 + 1 - 2));
	/* VE0: R32G32B32_FLOAT position from VB offset 0 → (x,y,z,1.0) */
	O(GEN6_VE0_VALID | (SURFACEFORMAT_R32G32B32_FLOAT << VE0_FORMAT_SHIFT));
	O((GEN4_VFCOMPONENT_STORE_SRC << VE1_VFCOMPONENT_0_SHIFT) |
	  (GEN4_VFCOMPONENT_STORE_SRC << VE1_VFCOMPONENT_1_SHIFT) |
	  (GEN4_VFCOMPONENT_STORE_SRC << VE1_VFCOMPONENT_2_SHIFT) |
	  (GEN4_VFCOMPONENT_STORE_1_FLT << VE1_VFCOMPONENT_3_SHIFT));
	/* VE1: R32G32_FLOAT UV from VB offset 12 → (u,v,0,1.0) */
	O(GEN6_VE0_VALID | (SURFACEFORMAT_R32G32_FLOAT << VE0_FORMAT_SHIFT) | (12 << VE0_OFFSET_SHIFT));
	O((GEN4_VFCOMPONENT_STORE_SRC << VE1_VFCOMPONENT_0_SHIFT) |
	  (GEN4_VFCOMPONENT_STORE_SRC << VE1_VFCOMPONENT_1_SHIFT) | (GEN4_VFCOMPONENT_STORE_0 << VE1_VFCOMPONENT_2_SHIFT) |
	  (GEN4_VFCOMPONENT_STORE_1_FLT << VE1_VFCOMPONENT_3_SHIFT));
	/* VE2: R32_FLOAT faceIdx from VB offset 20 → (faceIdx,0,0,1.0) */
	O(GEN6_VE0_VALID | (SURFACEFORMAT_R32_FLOAT << VE0_FORMAT_SHIFT) | (20 << VE0_OFFSET_SHIFT));
	O((GEN4_VFCOMPONENT_STORE_SRC << VE1_VFCOMPONENT_0_SHIFT) | (GEN4_VFCOMPONENT_STORE_0 << VE1_VFCOMPONENT_1_SHIFT) |
	  (GEN4_VFCOMPONENT_STORE_0 << VE1_VFCOMPONENT_2_SHIFT) |
	  (GEN4_VFCOMPONENT_STORE_1_FLT << VE1_VFCOMPONENT_3_SHIFT));

	O(GEN8_3DSTATE_VF_INSTANCING | (3 - 2));
	O(0);
	O(0);
	O(GEN8_3DSTATE_VF_INSTANCING | (3 - 2));
	O(1);
	O(0);
	O(GEN8_3DSTATE_VF_INSTANCING | (3 - 2));
	O(2);
	O(0);

	/* Disable system-generated values (VertexID, InstanceID) */
	O(GEN8_3DSTATE_VF_SGVS);
	O(0);

	/* Cube VB: pitch=24 (R32G32B32_FLOAT pos 12B + R32G32_FLOAT uv 8B + R32_FLOAT faceIdx 4B) */
	O(GEN4_3DSTATE_VERTEX_BUFFERS | (1 + 4 * 1 - 2));
	O(GEN8_VB0_BUFFER_ADDR_MOD_EN | VB0_L3_BYPASS_DISABLE | (mocs_cached << VB0_MOCS_SHIFT) |
	  (CUBE_VERTEX_SIZE << VB0_BUFFER_PITCH_SHIFT));
	p->cube_vb_lo = c->ci;
	O(0);
	p->cube_vb_hi = c->ci;
	O(0);
	O(NUM_VERTS * CUBE_VERTEX_SIZE); /* 36 * 24 = 864 bytes */

	if (g_bb_gen12) {
		for (i = 0; i < 6; i++) {
			O(GEN7_3DSTATE_BINDING_TABLE_POINTERS_PS);
			O(cube_bt_off[i]);
			O(GEN4_3DPRIMITIVE | (7 - 2));
			O(0);
			O(6); /* one face */
			O(i * 6);
			O(1);
			O(0);
			O(0);
		}
	} else {
		/* Xe2's pixel shader branches on faceIdx across all six faces. */
		O(GEN4_3DPRIMITIVE | (7 - 2));
		O(0);
		O(NUM_VERTS);
		O(0);
		O(1);
		O(0);
		O(0);
	}

	/* End */
	O(GFX3_PIPE_CONTROL | (6 - 2));
	O(PIPE_CONTROL_CS_STALL | PIPE_CONTROL_RT_FLUSH | PIPE_CONTROL_DC_FLUSH);
	O(0);
	O(0);
	O(0);
	O(0);
	O(MI_BATCH_BUFFER_END);

	if (c->ci >= c->si) {
		(void)dprintf(STDERR_FILENO, "ERROR: template overflow ci=%u si=%u\n", c->ci, c->si);
		return -1;
	}
	return 0;
}
#undef O

/* ══════════════════════════════════════════════════════════════════════
 *  Per-frame render
 * ══════════════════════════════════════════════════════════════════════ */

/**
 * render_frame - Instantiate the template, patch addresses, and submit.
 * @fd:            Device file descriptor
 * @bb:            Freshly allocated batch buffer GPUVM
 * @tmpl:          Template DWORDs from build_template()
 * @tmpl_bytes:    Size of @tmpl in bytes
 * @p:             Patch table (dword indices into the template)
 * @mvp:           16-float MVP matrix for this frame
 * @fb_gpu:        GPU address of the render target surface
 * @depth_gpu:     GPU address of the depth buffer
 * @hiz_gpu:       GPU address of the HiZ buffer (0 if none)
 * @tex_gpus:      Per-face texture GPU addresses
 * @num_textures:  Number of valid textures
 * @extra_handles: Additional GPUVM handles for the exec (FB, depth, tex, etc.)
 * @extra_count:   Number of entries in @extra_handles
 * @eq_id:         Exec queue ID
 *
 * Returns 0 on success, -1 on failure.
 */
static int render_frame(int fd, struct gpuvm *bb, uint32_t *tmpl, uint32_t tmpl_bytes, const struct patch_table *p,
						const float *mvp, uint64_t fb_gpu, uint64_t depth_gpu, uint64_t hiz_gpu,
						const uint64_t tex_gpus[6], int num_textures, uint32_t *extra_handles, uint32_t extra_count,
						uint32_t eq_id, uint32_t *seqno_out)
{
	uint32_t *m = map_gpuvm(fd, bb);
	if (!m) {
		return -1;
	}

	memcpy(m, tmpl, tmpl_bytes);

	uint64_t bg = bb->gpu;

	/* SBA */
	m[p->sba_surf_lo] = (uint32_t)bg | BASE_ADDRESS_MODIFY;
	m[p->sba_surf_hi] = (uint32_t)(bg >> 32);
	m[p->sba_dyn_lo] = (uint32_t)bg | BASE_ADDRESS_MODIFY;
	m[p->sba_dyn_hi] = (uint32_t)(bg >> 32);
	m[p->sba_instr_lo] = (uint32_t)bg | BASE_ADDRESS_MODIFY;
	m[p->sba_instr_hi] = (uint32_t)(bg >> 32);

	/* BT pool */
	m[p->bt_pool_lo] = (uint32_t)bg;
	m[p->bt_pool_hi] = (uint32_t)(bg >> 32);

	/* FB address in surface states */
	m[p->clear_ss8] = (uint32_t)fb_gpu;
	m[p->clear_ss9] = (uint32_t)(fb_gpu >> 32);
	m[p->cube_ss8] = (uint32_t)fb_gpu;
	m[p->cube_ss9] = (uint32_t)(fb_gpu >> 32);

	/* Texture GPU addresses in surface states */
	for (int i = 0; i < 6; i++) {
		int ti = (num_textures > 0) ? (i % num_textures) : 0;
		if (num_textures > 0) {
			m[p->tex_ss8[i]] = (uint32_t)tex_gpus[ti];
			m[p->tex_ss9[i]] = (uint32_t)(tex_gpus[ti] >> 32);
		}
	}

	/* VB addresses */
	uint64_t cvb_gpu = bg + p->clear_vb_byte_off;
	m[p->clear_vb_lo] = (uint32_t)cvb_gpu;
	m[p->clear_vb_hi] = (uint32_t)(cvb_gpu >> 32);

	/* Static cube VB address */
	uint64_t cubevb_gpu = bg + p->cube_vb_byte_off;
	m[p->cube_vb_lo] = (uint32_t)cubevb_gpu;
	m[p->cube_vb_hi] = (uint32_t)(cubevb_gpu >> 32);

	/* Write MVP matrix into push constant buffer area */
	memcpy(&m[p->mvp_dw_idx], mvp, 16 * sizeof(float));

	/* Patch VS push-constant buffer pointer to MVP data */
	uint64_t mvp_gpu = bg + p->mvp_byte_off;
	if (g_bb_gen12) {
		/* CONSTANT_VS Buffer[3]: raw 32-byte-aligned address (read length is
		 * carried separately in the command, not in the low address bits). */
		m[p->const_vs_buf_lo] = (uint32_t)mvp_gpu;
	} else {
		m[p->const_vs_buf_lo] = ((uint32_t)mvp_gpu & ~0x1Fu) | 2; /* Read Length=2 in bits[4:0] */
	}
	m[p->const_vs_buf_hi] = (uint32_t)(mvp_gpu >> 32);

	/* Depth buffer address */
	if (p->depth_ss2) {
		m[p->depth_ss2] = (uint32_t)depth_gpu;
		m[p->depth_ss3] = (uint32_t)(depth_gpu >> 32);
	}

	/* HiZ buffer address */
	if (p->hiz_ss2) {
		m[p->hiz_ss2] = (uint32_t)hiz_gpu;
		m[p->hiz_ss3] = (uint32_t)(hiz_gpu >> 32);
	}

	munmap(m, bb->size);
	return submit_batch(fd, bb, extra_handles, extra_count, eq_id, seqno_out);
}

/* ══════════════════════════════════════════════════════════════════════
 *  main
 * ══════════════════════════════════════════════════════════════════════ */

#define MAX_OUTPUT_DISPLAYS 4

static int discover_all_displays(int fd, struct iegd_display_info *displays, int max_displays)
{
	struct iegd_display_list list = {0};
	int count = 0;

	if (ioctl(fd, IEGD_IOCTL_GET_DISPLAY_LIST, &list) < 0) {
		return -1;
	}
	count = (int)list.count;
	if (count > max_displays) {
		count = max_displays;
	}
	memcpy(displays, list.displays, (size_t)count * sizeof(*displays));
	return count;
}

struct render_display
{
	struct gpuvm *depth_gpuvm;
	struct gpuvm *hiz_gpuvm;
	struct local_fb_info fbs[2];
	int front_fb_index;
	int fb_compressed;
	struct iegd_display_info disp;
};

/* ── Shared (read-only) render inputs for full-screen per-monitor threads ── */
struct cube_shared
{
	int fd;
	struct gpuvm **tex_gpuvms;
	uint64_t *tex_gpus;
	int num_textures;
	struct gpuvm *digits_gpuvm;
	uint32_t digits_w, digits_h, digits_stride;
	struct timespec t0;
};

/**
 * @brief Render one cube frame (+ optional FPS overlay) into @p fb and wait.
 *
 * Builds the MVP from @p t, patches the per-display template into the caller's
 * reusable @p bb batch, submits on @p eq_id, draws the FPS overlay into @p fps_bb
 * (may be NULL to skip), and waits for GPU completion. Does not present. Uses
 * only read-only shared state plus the caller's per-display template/depth/HiZ
 * and per-thread batch buffers, so it is safe to run concurrently per monitor.
 *
 * @return 0 on success, -1 on failure.
 */
static int cube_render_to(const struct cube_shared *sh, int eq_id, struct render_display *rdisp, uint32_t *tmpl,
						  const struct patch_table *pts, struct local_fb_info *fb, double t, int show_fps,
						  uint32_t cur_fps, struct gpuvm *bb, struct gpuvm *fps_bb)
{
	float proj[16], view[16], rotX[16], rotY[16], model[16], tmp[16], mvp[16];
	uint32_t rw = fb->width, rh = fb->height;

	mat4_perspective(proj, 45.0f * (3.14159265f / 180.0f), (float)rw / (float)rh, 0.1f, 100.0f);
	mat4_translate(view, 0, 0, -2.2f);
	mat4_rotate(rotX, t * 0.7f, 1, 0, 0);
	mat4_rotate(rotY, t * 1.0f, 0, 1, 0);
	mat4_multiply(model, rotY, rotX);
	mat4_multiply(tmp, view, model);
	mat4_multiply(mvp, proj, tmp);

	uint32_t handles[32];
	uint32_t hc = 0;
	handles[hc++] = fb->handle;
	handles[hc++] = rdisp->depth_gpuvm->handle;
	if (rdisp->hiz_gpuvm) {
		handles[hc++] = rdisp->hiz_gpuvm->handle;
	}
	for (int ti = 0; ti < sh->num_textures; ti++) {
		handles[hc++] = sh->tex_gpuvms[ti]->handle;
	}

	uint32_t last_seqno = 0;
	if (render_frame(sh->fd, bb, tmpl, BB_SIZE, pts, mvp, fb->gpu_addr, rdisp->depth_gpuvm->gpu,
					 rdisp->hiz_gpuvm ? rdisp->hiz_gpuvm->gpu : 0, sh->tex_gpus, sh->num_textures, handles, hc,
					 (uint32_t)eq_id, &last_seqno) < 0) {
		return -1;
	}

	if (show_fps && sh->digits_gpuvm && fps_bb && cur_fps > 0) {
		uint32_t *fm = map_gpuvm(sh->fd, fps_bb);
		if (fm) {
			struct render_surface dst_surf = {
				.width = fb->width,
				.height = fb->height,
				.stride = fb->stride,
				.format = SURFACEFORMAT_B8G8R8A8_UNORM,
				.tiling = iegd_tiling_to_tilemode(fb->tiling),
				.mocs_index = 2, /* Xe2 MOCS value; unused on Gen12 */
				.gpu_addr = fb->gpu_addr,
				.compression_format = rdisp->fb_compressed ? CMF_R8_G8_B8_A8 : 0u,
			};
			struct render_surface dig_surf = {
				.width = sh->digits_w,
				.height = sh->digits_h,
				.stride = sh->digits_stride,
				.format = SURFACEFORMAT_B8G8R8A8_UNORM,
				.tiling = g_cube_tex_tilemode,
				.gpu_addr = sh->digits_gpuvm->gpu,
				.cached = 1,
			};
			struct blit_ctx bctx;
			if (build_blit_start(&bctx, fm, fps_bb->gpu, fps_bb->size, &dst_surf) == 0 &&
				fps_overlay_blit(&bctx, &dig_surf, cur_fps, fb->width, fb->height, 0.5f) == 0 &&
				build_blit_end(&bctx) == 0) {
				munmap(fm, fps_bb->size);
				uint32_t fh[2] = {fb->handle, sh->digits_gpuvm->handle};
				if (submit_batch(sh->fd, fps_bb, fh, 2, (uint32_t)eq_id, &last_seqno) < 0) {
					(void)dprintf(STDERR_FILENO, "WARNING: FPS overlay submit failed: %s\n", IEGD_TEST_STRERR(errno));
				}
			} else {
				munmap(fm, fps_bb->size);
			}
		}
	}

	if (last_seqno && iegd_wait(sh->fd, eq_id, last_seqno, -1) < 0) {
		(void)dprintf(STDERR_FILENO, "ERROR: WAIT_SEQNO: %s\n", IEGD_TEST_STRERR(errno));
		return -1;
	}
	return 0;
}

/* ── Per-monitor render thread (full-screen mode) ────────────────────── */
struct cube_thread_ctx
{
	const struct cube_shared *sh;
	struct render_display *rdisp;
	uint32_t *tmpl; /* this display's pipeline template */
	const struct patch_table *pts;
	atomic_int *p_show_fps;
	int eq_id; /* own exec queue */
	int index;
	uint32_t frames;
	int failed;
};

/**
 * @brief Render loop for one monitor: draw the cube, page-flip, until g_quit.
 */
static void *cube_display_thread(void *arg)
{
	struct cube_thread_ctx *c = arg;
	uint32_t cur_fps = 0, frames_since_fps = 0;
	struct timespec fps_start;

	printf("Monitor %d: render thread started on %s\n", c->index, c->rdisp->disp.display_name);

	/* Reusable per-thread batch buffers (BIND keeps them PPGTT-mapped across
	 * submits). WAIT_SEQNO inside cube_render_to() guarantees the GPU is done
	 * before the next frame rewrites them. */
	struct gpuvm *bb = alloc_gpuvm(c->sh->fd, BB_SIZE, IEGD_ALLOC_BIND);
	struct gpuvm *fps_bb = c->sh->digits_gpuvm ? alloc_gpuvm(c->sh->fd, 16384, IEGD_ALLOC_BIND) : NULL;
	if (!bb) {
		(void)dprintf(STDERR_FILENO, "ERROR: alloc batch buffer for monitor %d\n", c->index);
		c->failed = 1;
		g_quit = 1;
		if (fps_bb) {
			free_gpuvm(c->sh->fd, fps_bb);
		}
		return NULL;
	}

	clock_gettime(CLOCK_MONOTONIC, &fps_start);

	while (!g_quit) {
		struct timespec now;
		clock_gettime(CLOCK_MONOTONIC, &now);
		double t = (double)(now.tv_sec - c->sh->t0.tv_sec) + ((double)(now.tv_nsec - c->sh->t0.tv_nsec) * 1e-9);

		int back = 1 - c->rdisp->front_fb_index;
		struct local_fb_info fb = c->rdisp->fbs[back];

		if (cube_render_to(c->sh, c->eq_id, c->rdisp, c->tmpl, c->pts, &fb, t, atomic_load(c->p_show_fps), cur_fps, bb,
						   fps_bb) < 0) {
			c->failed = 1;
			g_quit = 1;
			break;
		}

		struct iegd_page_flip flip = {.handle = fb.handle, .flags = 0};
		struct iegd_page_flip_wait flip_wb = {.pipe = 0, .flags = IEGD_PAGE_FLIP_QUERY, .sequence = 0};
		snprintf(flip.display_name, sizeof(flip.display_name), "%s", c->rdisp->disp.display_name);
		snprintf(flip_wb.display_name, sizeof(flip_wb.display_name), "%s", c->rdisp->disp.display_name);
		if (ioctl(c->sh->fd, IEGD_IOCTL_WAIT_PAGE_FLIP, &flip_wb) < 0) {
			c->failed = 1;
			g_quit = 1;
			break;
		}
		flip_wb.flags = 0;
		if (ioctl(c->sh->fd, IEGD_IOCTL_PAGE_FLIP, &flip) < 0) {
			c->failed = 1;
			g_quit = 1;
			break;
		}
		{
			int r = 0;
			do {
				r = ioctl(c->sh->fd, IEGD_IOCTL_WAIT_PAGE_FLIP, &flip_wb);
			} while (r < 0 && errno == EINTR);
			if (r < 0) {
				c->failed = 1;
				g_quit = 1;
				break;
			}
		}
		c->rdisp->front_fb_index = 1 - c->rdisp->front_fb_index;

		c->frames++;
		frames_since_fps++;
		struct timespec fps_now;
		clock_gettime(CLOCK_MONOTONIC, &fps_now);
		double elapsed =
			(double)(fps_now.tv_sec - fps_start.tv_sec) + (double)(fps_now.tv_nsec - fps_start.tv_nsec) / 1e9;
		if (elapsed >= 1.0) {
			cur_fps = (uint32_t)(frames_since_fps / elapsed + 0.5);
			fps_start = fps_now;
			frames_since_fps = 0;
		}
	}

	free_gpuvm(c->sh->fd, bb);
	if (fps_bb) {
		free_gpuvm(c->sh->fd, fps_bb);
	}
	return NULL;
}

int main(int argc, char *argv[])
{
	struct render_display displays[MAX_OUTPUT_DISPLAYS] = {0};
	int display_count = 0;
	int fd = 0, eq_id = -1, ret = 1;
	struct termios orig_tio, raw_tio;
	struct texture_info textures[6] = {0};
	int num_textures = 0;
	struct gpuvm *tex_gpuvms[6] = {0};
	uint64_t tex_gpus[6] = {0};
	int tex_compressed[6] = {0};
	int try_compress = 1; /* gated on IEGD_CAP_FLAT_CCS once the device opens */
	static uint32_t tmpls[MAX_OUTPUT_DISPLAYS][BB_SIZE / 4];
	struct patch_table pts[MAX_OUTPUT_DISPLAYS] = {0};

	/* FPS overlay state */
	struct gpuvm *digits_gpuvm = NULL;
	uint32_t digits_w = 0, digits_h = 0, digits_stride = 0;
	uint32_t cur_fps = 0;

	/* Prism state */
	int use_prism = 0;
	int win_x = DEFAULT_WIN_X, win_y = DEFAULT_WIN_Y;
	int win_w = DEFAULT_WIN_W, win_h = DEFAULT_WIN_H;
	struct prism_client pc;
	prism_client_init(&pc);

	char target_display[IEGD_DISPLAY_NAME_LEN] = {0};

	/* Optional args: [-h|--help] [-d display] [x y w h] */
	int pos_args[4];
	int npos = 0;
	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], "-d") == 0 && i + 1 < argc) {
			snprintf(target_display, sizeof(target_display), "%s", argv[++i]);
		} else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
			printf("Usage: %s [-h|--help] [-d display] [x y w h]\n\n", argv[0]);
			printf("Render a textured rotating 3D cube with hardware depth\n");
			printf("buffer and HiZ.  Loads JPG textures from the executable's\n");
			printf("directory (one per cube face, up to 6).\n\n");
			printf("If the Prism compositor is running, renders in a window;\n");
			printf("otherwise falls back to full-screen display mode.\n\n");
			printf("Options:\n");
			printf("  -h, --help  Show this help message and exit\n");
			printf("  -d display  Target display name (e.g. HDMI-0, DP-1)\n\n");
			printf("Arguments:\n");
			printf("  x y w h Window position and size (default %d %d %d %d)\n", DEFAULT_WIN_X, DEFAULT_WIN_Y,
				   DEFAULT_WIN_W, DEFAULT_WIN_H);
			printf("\nExamples:\n");
			printf("  %s                        # display mode (or Prism window at defaults)\n", argv[0]);
			printf("  %s -d HDMI-0              # display mode on HDMI-0\n", argv[0]);
			printf("  %s 100 100 640 480        # Prism window at (100,100) 640x480\n", argv[0]);
			return 0;
		} else if (npos < 4) {
			char *endptr = NULL;
			long val = strtol(argv[i], &endptr, 10);
			if (*endptr == '\0') {
				pos_args[npos++] = (int)val;
			}
		}
	}
	if (npos >= 4) {
		win_x = pos_args[0];
		win_y = pos_args[1];
		win_w = (pos_args[2] > 0) ? pos_args[2] : DEFAULT_WIN_W;
		win_h = (pos_args[3] > 0) ? pos_args[3] : DEFAULT_WIN_H;
		if (win_x < 0) {
			win_x = 0;
		}
		if (win_y < 0) {
			win_y = 0;
		}
		if (win_w < 64) {
			win_w = 64;
		}
		if (win_h < 64) {
			win_h = 64;
		}
	}

	if (isatty(STDIN_FILENO)) {
		tcgetattr(STDIN_FILENO, &orig_tio);
		raw_tio = orig_tio;
		raw_tio.c_lflag &= ~(ICANON | ECHO);
		tcsetattr(STDIN_FILENO, TCSANOW, &raw_tio);
	}

	fd = open("/dev/iegd", O_RDWR);
	if (fd < 0) {
		(void)dprintf(STDERR_FILENO, "ERROR: open /dev/iegd: %s\n", IEGD_TEST_STRERR(errno));
		if (isatty(STDIN_FILENO)) {
			tcsetattr(STDIN_FILENO, TCSANOW, &orig_tio);
		}
		return 1;
	}
	signal(SIGINT, quit_handler);
	signal(SIGTERM, quit_handler);

	/* Gen12/TGL uses different 3D command encodings and EU shaders than Xe2, and
	 * cannot tile textures as Tile-4. Select the Gen12 path for this process's
	 * batches, Tile-Y textures, and Tile-Y compositor surfaces (TGL scans out
	 * Tile-Y). */
	{
		enum iegd_test_platform plat = iegd_platform_from_fd(fd);
		uint32_t caps = iegd_caps_from_fd(fd);
		if (plat == IEGD_TEST_PLATFORM_TGL) {
			bb_set_gen12(1);
			g_cube_depth_ops = &cube_tgl_depth_ops;
			g_cube_tex_tiling = IEGD_TILING_Y;
			g_cube_tex_tilemode = TILEMODE_YMAJOR;
			g_cube_fb_req_tiling = IEGD_TILING_Y;
		}
		/* Only attempt flat-CCS compression/promotion where the HW supports it. */
		try_compress = !!(caps & IEGD_CAP_FLAT_CCS);
		printf("Platform: %s\n", iegd_name_from_fd(fd));
	}

	/* ── Try Prism compositor — if available, use window mode ─── */
	if (prism_connect(fd, &pc, "cube", win_x, win_y, win_w, win_h, g_cube_fb_req_tiling,
					  try_compress ? CMF_R8_G8_B8_A8 : 0, target_display) == 0) {
		use_prism = 1;
		displays[0].fb_compressed = pc.buf_compression_format != 0;
		printf("Prism compositor detected, connected (id=%u)%s\n", pc.id,
			   displays[0].fb_compressed ? " [compressed]" : "");
		printf("  window: x=%d y=%d w=%d h=%d\n", win_x, win_y, win_w, win_h);
	} else {
		printf("  Prism not running, using display mode\n");
	}

	/* Framebuffer setup */
	if (use_prism) {
		/*
		 * Prism mode: render to shared buffers.
		 * Set fbs[0] dimensions to window size for build_template.
		 */
		displays[0].fbs[0].width = (uint32_t)win_w;
		displays[0].fbs[0].height = (uint32_t)win_h;
		displays[0].fbs[0].stride = pc.buf_stride;
		displays[0].fbs[0].tiling = pc.buf_tiling;
		displays[0].fbs[0].gpu_addr = pc.bufs_alloc[0].gpu_addr;
		displays[0].fbs[0].handle = pc.bufs_alloc[0].handle;
		displays[0].fbs[1] = displays[0].fbs[0];
		displays[0].front_fb_index = 0;
		display_count = 1;
	} else {
		if (target_display[0] != '\0') {
			struct iegd_display_info found[MAX_OUTPUT_DISPLAYS] = {{0}};

			display_count = discover_all_displays(fd, found, MAX_OUTPUT_DISPLAYS);
			if (display_count < 0) {
				(void)dprintf(STDERR_FILENO, "ERROR: GET_DISPLAY_LIST failed: %s\n", IEGD_TEST_STRERR(errno));
				goto out;
			}
			for (int i = 0; i < display_count; i++) {
				if (strcmp(found[i].display_name, target_display) == 0) {
					displays[0].disp = found[i];
					display_count = 1;
					break;
				}
			}
			if (display_count != 1 || strcmp(displays[0].disp.display_name, target_display) != 0) {
				(void)dprintf(STDERR_FILENO, "ERROR: Display %s not found\n", target_display);
				goto out;
			}
		} else {
			struct iegd_display_info found[MAX_OUTPUT_DISPLAYS] = {{0}};
			display_count = discover_all_displays(fd, found, MAX_OUTPUT_DISPLAYS);
			if (display_count < 0) {
				(void)dprintf(STDERR_FILENO, "ERROR: GET_DISPLAY_LIST failed: %s\n", IEGD_TEST_STRERR(errno));
				goto out;
			}
			for (int i = 0; i < display_count; i++) {
				displays[i].disp = found[i];
			}
		}

		if (display_count == 0) {
			(void)dprintf(STDERR_FILENO, "ERROR: No active displays found\n");
			goto out;
		}

		for (int d = 0; d < display_count; d++) {
			struct render_display *rdisp = &displays[d];
			struct iegd_alloc_gpuvm scan_alloc[2] = {0};

			printf("Output display: %s (index %u)%s\n", rdisp->disp.display_name, rdisp->disp.display_index,
				   target_display[0] != '\0' ? "" : " [default/all enabled]");

			int scanout_compressed = try_compress;

		retry_display_scanout:
			for (int i = 0; i < 2; i++) {
				scan_alloc[i].size = 0; /* ignored for IEGD_ALLOC_SCANOUT */
				scan_alloc[i].vma_alignment = 1;
				scan_alloc[i].flags =
					scanout_compressed ? (IEGD_ALLOC_SCANOUT | IEGD_ALLOC_COMPRESSED) : IEGD_ALLOC_SCANOUT;
				snprintf(scan_alloc[i].display_name, sizeof(scan_alloc[i].display_name), "%s",
						 rdisp->disp.display_name);
				scan_alloc[i].pad = 0;
				if (ioctl(fd, IEGD_IOCTL_ALLOC_GPUVM, &scan_alloc[i]) < 0) {
					int saved_errno = errno;

					if (scanout_compressed && saved_errno == EOPNOTSUPP) {
						for (int j = 0; j < i; j++) {
							struct iegd_close_gpuvm h = {.handle = scan_alloc[j].handle};
							ioctl(fd, IEGD_IOCTL_CLOSE_GPUVM, &h);
							scan_alloc[j].handle = 0;
							rdisp->fbs[j].handle = 0;
						}
						scanout_compressed = 0;
						goto retry_display_scanout;
					}

					if (saved_errno == EACCES) {
						dprintf(STDERR_FILENO,
								"ERROR: ALLOC_GPUVM(SCANOUT%s)[%d]: not the display owner "
								"(another process holds scanout/page-flip permission)\n",
								scanout_compressed ? "|COMPRESSED" : "", i);
						ret = 0;
					} else {
						dprintf(STDERR_FILENO, "ERROR: ALLOC_GPUVM(SCANOUT%s)[%d]: %s\n",
								scanout_compressed ? "|COMPRESSED" : "", i, IEGD_TEST_STRERR(saved_errno));
					}
					for (int j = 0; j < i; j++) {
						struct iegd_close_gpuvm h = {.handle = scan_alloc[j].handle};
						ioctl(fd, IEGD_IOCTL_CLOSE_GPUVM, &h);
						rdisp->fbs[j].handle = 0;
					}
					goto out;
				}

				rdisp->fbs[i].width = rdisp->disp.width;
				rdisp->fbs[i].height = rdisp->disp.height;
				rdisp->fbs[i].stride = rdisp->disp.stride;
				rdisp->fbs[i].size = scan_alloc[i].size;
				rdisp->fbs[i].tiling = rdisp->disp.tiling;
				rdisp->fbs[i].gpu_addr = scan_alloc[i].gpu_addr;
				rdisp->fbs[i].handle = scan_alloc[i].handle;
			}
			rdisp->fb_compressed = scanout_compressed;
			rdisp->front_fb_index = 0;
		}
	}

	if (use_prism) {
		displays[0].fb_compressed = pc.buf_compression_format != 0;
	}

	printf("FB: %ux%u stride=%u tiling=%s%s\n", displays[0].fbs[0].width, displays[0].fbs[0].height,
		   displays[0].fbs[0].stride, tiling_name(displays[0].fbs[0].tiling),
		   displays[0].fb_compressed ? " [compressed]" : "");

	/* Exec queue */
	{
		struct iegd_exec_queue_create qc = {
			.engine_class = IEGD_ENGINE_CLASS_RENDER,
			.num_batchbuffers = 1,
		};
		if (ioctl(fd, IEGD_IOCTL_EXEC_QUEUE_CREATE, &qc) < 0) {
			(void)dprintf(STDERR_FILENO, "ERROR: EXEC_QUEUE_CREATE: %s\n", IEGD_TEST_STRERR(errno));
			goto out;
		}
		eq_id = (int)qc.exec_queue_id;
	}

	/* Load JPG textures from executable's directory */
	num_textures = load_textures(argv[0], textures);
	if (num_textures == 0) {
		/* Generate a small 64x64 checkerboard fallback texture (BGRA) */
		const uint32_t fw_tex = 64, fh_tex = 64;
		uint8_t *fallback = malloc((size_t)fw_tex * fh_tex * 4);
		if (!fallback) {
			(void)dprintf(STDERR_FILENO, "ERROR: malloc fallback texture\n");
			goto out;
		}
		for (uint32_t y = 0; y < fh_tex; y++) {
			for (uint32_t x = 0; x < fw_tex; x++) {
				int dark = (int)(((x / 8) ^ (y / 8)) & 1);
				uint32_t c = dark ? 0xFF404040 : 0xFFC0C0C0; /* BGRA grey checkerboard */
				memcpy(&fallback[((size_t)y * fw_tex + x) * 4], &c, 4);
			}
		}
		textures[0].width = fw_tex;
		textures[0].height = fh_tex;
		textures[0].stride = compute_stride(fw_tex, g_cube_tex_tiling);
		textures[0].pixels = fallback;
		num_textures = 1;
		printf("  Using fallback checkerboard texture (%ux%u)\n", fw_tex, fh_tex);
	}

	/* Upload textures to GPU (Tile-4 swizzled) */
	for (int i = 0; i < num_textures; i++) {
		uint32_t sz = compute_buf_size(textures[i].stride, textures[i].height, g_cube_tex_tiling);
		tex_gpuvms[i] = alloc_gpuvm(fd, sz, IEGD_ALLOC_BIND);
		if (!tex_gpuvms[i]) {
			(void)dprintf(STDERR_FILENO, "ERROR: alloc_gpuvm for texture %d\n", i);
			goto out;
		}
		tex_gpus[i] = tex_gpuvms[i]->gpu;
		void *dst = map_gpuvm(fd, tex_gpuvms[i]);
		if (!dst) {
			(void)dprintf(STDERR_FILENO, "ERROR: map_gpuvm for texture %d\n", i);
			goto out;
		}
		memset(dst, 0, sz);
		for (uint32_t y = 0; y < textures[i].height; y++) {
			for (uint32_t x = 0; x < textures[i].width; x++) {
				uint32_t pixel = ((uint32_t *)textures[i].pixels)[y * textures[i].width + x];
				put_pixel(dst, x, y, textures[i].stride, g_cube_tex_tiling, pixel);
			}
		}
		munmap(dst, tex_gpuvms[i]->size);
		stbi_image_free(textures[i].pixels);
		textures[i].pixels = NULL;

		/* Promote to flat-CCS via RCS render-copy (Xe2/Xe3). */
		if (try_compress) {
			struct iegd_alloc_gpuvm swap = {
				.handle = tex_gpuvms[i]->handle,
				.gpu_addr = tex_gpuvms[i]->gpu,
				.size = sz,
			};
			if (iegd_ccs_promote_gpuvm_to_compressed_rcs(fd, textures[i].width, textures[i].height, textures[i].stride,
														 sz, &swap) == 0) {
				tex_gpuvms[i]->handle = swap.handle;
				tex_gpuvms[i]->gpu = swap.gpu_addr;
				tex_gpus[i] = swap.gpu_addr;
				tex_compressed[i] = 1;
				printf("  tex[%d] %ux%u promoted to flat-CCS\n", i, textures[i].width, textures[i].height);
			} else {
				printf("  tex[%d] %ux%u kept uncompressed (promote failed)\n", i, textures[i].width,
					   textures[i].height);
			}
		}
	}

	for (int d = 0; d < display_count; d++) {
		struct render_display *rdisp = &displays[d];
		uint32_t depth_tiling = g_cube_depth_ops->depth_tiling();
		uint32_t depth_pitch = compute_stride(rdisp->fbs[0].width, depth_tiling);
		uint32_t depth_size = compute_buf_size(depth_pitch, rdisp->fbs[0].height, depth_tiling);
		uint32_t hiz_pitch = ((depth_pitch + 511) / 512) * 128;
		uint32_t hiz_alloc_height = g_cube_depth_ops->hiz_alloc_height(rdisp->fbs[0].height);
		uint32_t hiz_size = compute_buf_size(hiz_pitch, hiz_alloc_height, depth_tiling);
		uint32_t fb_tiling = iegd_tiling_to_tilemode(rdisp->fbs[0].tiling);

		rdisp->depth_gpuvm = alloc_gpuvm(fd, depth_size, IEGD_ALLOC_BIND);
		if (!rdisp->depth_gpuvm) {
			(void)dprintf(STDERR_FILENO, "ERROR: alloc depth GPUVM (%u bytes)\n", depth_size);
			goto out;
		}
		rdisp->hiz_gpuvm = alloc_gpuvm(fd, hiz_size, IEGD_ALLOC_BIND);
		if (!rdisp->hiz_gpuvm) {
			(void)dprintf(STDERR_FILENO, "ERROR: alloc HiZ GPUVM (%u bytes)\n", hiz_size);
			goto out;
		}
		if (build_template(tmpls[d], BB_SIZE, rdisp->fbs[0].width, rdisp->fbs[0].height, rdisp->fbs[0].stride,
						   fb_tiling, textures, num_textures, rdisp->fb_compressed, tex_compressed, &pts[d]) < 0) {
			goto out;
		}
	}

	/* Load FPS digit sprite sheet (digits16x16) */
	{
		char dir[PATH_MAX];
		ssize_t link_len = readlink("/proc/self/exe", dir, sizeof(dir) - 1);
		if (link_len > 0) {
			dir[link_len] = '\0';
		} else {
			(void)iegd_test_copy_cstr_bounded(dir, sizeof(dir), argv[0]);
		}
		char *d = dirname(dir); // NOLINT(concurrency-mt-unsafe)
		char dig_path[PATH_MAX];
		if (iegd_test_join_path_bounded(dig_path, sizeof(dig_path), d, "digits16x16") < 0) {
			(void)dprintf(STDERR_FILENO, "WARNING: digits path too long\n");
			dig_path[0] = '\0';
		}
		int dw = 0, dh = 0, dch = 0;
		uint8_t *ddata = stbi_load(dig_path, &dw, &dh, &dch, 4);
		if (ddata && dw > 0 && dh > 0) {
			/* RGBA → BGRA in-place */
			for (int i = 0; i < dw * dh; i++) {
				uint8_t tmp = ddata[(size_t)i * 4 + 0];
				ddata[(size_t)i * 4 + 0] = ddata[(size_t)i * 4 + 2];
				ddata[(size_t)i * 4 + 2] = tmp;
			}
			digits_w = (uint32_t)dw;
			digits_h = (uint32_t)dh;
			digits_stride = compute_stride(digits_w, g_cube_tex_tiling);
			uint32_t dsz = compute_buf_size(digits_stride, digits_h, g_cube_tex_tiling);
			digits_gpuvm = alloc_gpuvm(fd, dsz, IEGD_ALLOC_BIND);
			if (digits_gpuvm) {
				void *dm = map_gpuvm(fd, digits_gpuvm);
				if (dm) {
					memset(dm, 0, dsz);
					for (int y = 0; y < dh; y++) {
						for (int x = 0; x < dw; x++) {
							uint32_t px = 0;
							memcpy(&px, &ddata[((size_t)y * dw + x) * 4], 4);
							put_pixel(dm, (uint32_t)x, (uint32_t)y, digits_stride, g_cube_tex_tiling, px);
						}
					}
					munmap(dm, dsz);
					printf("  FPS digits: %s %dx%d\n", dig_path, dw, dh);
				} else {
					free_gpuvm(fd, digits_gpuvm);
					digits_gpuvm = NULL;
				}
			}
			stbi_image_free(ddata);
		} else if (ddata) {
			stbi_image_free(ddata);
		}
	}

	printf("Rendering — press 'q' to quit, 'f' to toggle FPS\n");

	struct cube_shared sh = {
		.fd = fd,
		.tex_gpuvms = tex_gpuvms,
		.tex_gpus = tex_gpus,
		.num_textures = num_textures,
		.digits_gpuvm = digits_gpuvm,
		.digits_w = digits_w,
		.digits_h = digits_h,
		.digits_stride = digits_stride,
	};
	clock_gettime(CLOCK_MONOTONIC, &sh.t0);
	atomic_int show_fps = 1;
	int total_frames = 0;

	if (!use_prism) {
		/* ── Full-screen: one render thread per monitor ── */
		struct cube_thread_ctx ctx[MAX_OUTPUT_DISPLAYS];
		pthread_t tids[MAX_OUTPUT_DISPLAYS];
		int spawned = 0;

		memset(ctx, 0, sizeof(ctx));
		for (int d = 0; d < display_count; d++) {
			ctx[d].sh = &sh;
			ctx[d].rdisp = &displays[d];
			ctx[d].tmpl = tmpls[d];
			ctx[d].pts = &pts[d];
			ctx[d].p_show_fps = &show_fps;
			ctx[d].index = d;

			struct iegd_exec_queue_create qc = {
				.engine_class = IEGD_ENGINE_CLASS_RENDER,
				.num_batchbuffers = 1,
			};
			if (ioctl(fd, IEGD_IOCTL_EXEC_QUEUE_CREATE, &qc) < 0) {
				(void)dprintf(STDERR_FILENO, "ERROR: EXEC_QUEUE_CREATE for display %d: %s\n", d,
							  IEGD_TEST_STRERR(errno));
				g_quit = 1;
				break;
			}
			ctx[d].eq_id = (int)qc.exec_queue_id;
			if (pthread_create(&tids[d], NULL, cube_display_thread, &ctx[d]) != 0) {
				(void)dprintf(STDERR_FILENO, "ERROR: pthread_create for display %d: %s\n", d, IEGD_TEST_STRERR(errno));
				struct iegd_exec_queue_destroy qd = {.exec_queue_id = (uint32_t)ctx[d].eq_id};
				ioctl(fd, IEGD_IOCTL_EXEC_QUEUE_DESTROY, &qd);
				ctx[d].eq_id = -1;
				g_quit = 1;
				break;
			}
			spawned++;
		}

		/* Main thread: keyboard only; rendering runs on the monitor threads. */
		while (!g_quit) {
			struct pollfd pfd = {.fd = STDIN_FILENO, .events = POLLIN};
			if (poll(&pfd, 1, 100) > 0) {
				char ch = 0;
				if (read(STDIN_FILENO, &ch, 1) == 1) {
					if (ch == 'q' || ch == 'Q') {
						break;
					}
					if (ch == 'f' || ch == 'F') {
						show_fps = !show_fps;
					}
				}
			}
		}
		g_quit = 1;

		/* Any display we failed to spawn has no joined context to flag; treat
		 * a partial spawn as failure. */
		ret = (spawned == display_count) ? 0 : 1;
		for (int d = 0; d < spawned; d++) {
			pthread_join(tids[d], NULL);
			total_frames += (int)ctx[d].frames;
			if (ctx[d].failed) {
				ret = 1;
			}
		}
		for (int d = 0; d < spawned; d++) {
			struct iegd_exec_queue_destroy qd = {.exec_queue_id = (uint32_t)ctx[d].eq_id};
			ioctl(fd, IEGD_IOCTL_EXEC_QUEUE_DESTROY, &qd);
		}
		printf("Done. %d frames.\n", total_frames);
	} else {
		/* ── Prism window: single-threaded ── */
		struct timespec fps_start;
		clock_gettime(CLOCK_MONOTONIC, &fps_start);
		uint32_t frames_since_fps = 0;
		int prism_err = 0;

		/* Reusable batch buffers (BIND) — same rationale as the monitor threads. */
		struct gpuvm *bb = alloc_gpuvm(fd, BB_SIZE, IEGD_ALLOC_BIND);
		struct gpuvm *fps_bb = digits_gpuvm ? alloc_gpuvm(fd, 16384, IEGD_ALLOC_BIND) : NULL;
		if (!bb) {
			(void)dprintf(STDERR_FILENO, "ERROR: alloc batch buffer\n");
			if (fps_bb) {
				free_gpuvm(fd, fps_bb);
			}
			goto out;
		}

		while (!g_quit) {
			struct timespec now;
			clock_gettime(CLOCK_MONOTONIC, &now);
			double t = (double)(now.tv_sec - sh.t0.tv_sec) + ((double)(now.tv_nsec - sh.t0.tv_nsec) * 1e-9);

			int prism_buf_idx = -1;
			int rc = prism_next_buffer(&pc, &prism_buf_idx);
			if (rc == 1) {
				usleep(1000);
				continue;
			}

			struct local_fb_info fb = {
				.width = (uint32_t)win_w,
				.height = (uint32_t)win_h,
				.stride = pc.buf_stride,
				.gpu_addr = pc.bufs_alloc[prism_buf_idx].gpu_addr,
				.handle = pc.bufs_alloc[prism_buf_idx].handle,
				.tiling = pc.buf_tiling,
			};

			if (cube_render_to(&sh, eq_id, &displays[0], tmpls[0], &pts[0], &fb, t, show_fps, cur_fps, bb, fps_bb) <
				0) {
				prism_err = 1;
				break;
			}
			if (prism_commit_buffer(&pc, prism_buf_idx) < 0) {
				prism_err = 1;
				break;
			}

			total_frames++;
			frames_since_fps++;
			struct timespec fps_now;
			clock_gettime(CLOCK_MONOTONIC, &fps_now);
			double fps_elapsed =
				(double)(fps_now.tv_sec - fps_start.tv_sec) + (double)(fps_now.tv_nsec - fps_start.tv_nsec) / 1e9;
			if (fps_elapsed >= 1.0) {
				cur_fps = (uint32_t)(frames_since_fps / fps_elapsed + 0.5);
				fps_start = fps_now;
				frames_since_fps = 0;
			}

			struct pollfd pfd = {.fd = STDIN_FILENO, .events = POLLIN};
			if (poll(&pfd, 1, 0) > 0) {
				char ch = 0;
				if (read(STDIN_FILENO, &ch, 1) == 1) {
					if (ch == 'q' || ch == 'Q') {
						break;
					}
					if (ch == 'f' || ch == 'F') {
						show_fps = !show_fps;
					}
				}
			}
		}

		free_gpuvm(fd, bb);
		if (fps_bb) {
			free_gpuvm(fd, fps_bb);
		}
		if (prism_err) {
			goto out;
		}

		printf("Done. %d frames.\n", total_frames);
		ret = 0;
	}

out:
	if (isatty(STDIN_FILENO)) {
		tcsetattr(STDIN_FILENO, TCSANOW, &orig_tio);
	}
	if (digits_gpuvm) {
		free_gpuvm(fd, digits_gpuvm);
	}
	for (int i = 0; i < num_textures; i++) {
		if (tex_gpuvms[i]) {
			free_gpuvm(fd, tex_gpuvms[i]);
		}
		if (textures[i].pixels) {
			stbi_image_free(textures[i].pixels);
		}
	}
	if (eq_id >= 0) {
		struct iegd_exec_queue_destroy qd = {.exec_queue_id = (uint32_t)eq_id};
		ioctl(fd, IEGD_IOCTL_EXEC_QUEUE_DESTROY, &qd);
	}
	if (use_prism) {
		prism_disconnect(fd, &pc);
	}
	for (int d = 0; d < display_count; d++) {
		if (displays[d].depth_gpuvm) {
			free_gpuvm(fd, displays[d].depth_gpuvm);
		}
		if (displays[d].hiz_gpuvm) {
			free_gpuvm(fd, displays[d].hiz_gpuvm);
		}
		if (!use_prism) {
			for (int i = 0; i < 2; i++) {
				if (displays[d].fbs[i].handle) {
					struct iegd_close_gpuvm h = {.handle = displays[d].fbs[i].handle};
					ioctl(fd, IEGD_IOCTL_CLOSE_GPUVM, &h);
				}
			}
		}
	}
	close(fd);
	return ret;
}
