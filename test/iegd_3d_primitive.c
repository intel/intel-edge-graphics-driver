/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 *
 * iegd_3d_primitive - Render GL 3D primitives from .prim files.
 *
 * Automatically discovers up to 10 .prim files in the same directory
 * as the executable, renders them one at a time (2-second interval),
 * and loops until a key is pressed.
 *
 * Each .prim file describes one or more primitives in a simple text format:
 *
 *   # Comment lines start with '#'
 *   primitive <type> [fill <solid|wireframe>] [color <r> <g> <b> <a>] [size <px>]
 *   vertex <x> <y>
 *   vertex <x> <y>
 *   ...
 *   end
 *
 * Supported primitive types:
 *   GL_POINTS, GL_LINES, GL_LINE_STRIP, GL_LINE_LOOP,
 *   GL_TRIANGLES, GL_TRIANGLE_STRIP, GL_TRIANGLE_FAN
 *
 * Vertex coordinates are NDC floats; the visible range is -1..+1 but
 * values outside that range are accepted (guardband-clipped by the HW).
 *
 * Example file (triangle.prim):
 *   primitive GL_TRIANGLES color 1.0 0.0 0.0 1.0
 *   vertex -0.5 -0.5
 *   vertex  0.5 -0.5
 *   vertex  0.0  0.5
 *   end
 */

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <errno.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include <dirent.h>
#include <termios.h>
#include <poll.h>
#include <time.h>
#include <mqueue.h>
#include <signal.h>
#include <limits.h>
#include <iegd_ioctl.h>

#include "iegd_tiles_helper.h"
#include "iegd_test_err.h"
#define PRISM_CLIENT_IMPLEMENTATION
#include "iegd_prism_client.h"
#include "build_render_bb.h"
#include "iegd_platform_helper.h"

/* ── Constants ────────────────────────────────────────────────────── */

#define BB_SIZE (64 * 1024)
#define BG_COLOR 0xFF404040
#define BG_R ((float)((BG_COLOR >> 16) & 0xFF) / 255.0f)
#define BG_G ((float)((BG_COLOR >> 8) & 0xFF) / 255.0f)
#define BG_B ((float)((BG_COLOR >> 0) & 0xFF) / 255.0f)
#define BG_A ((float)((BG_COLOR >> 24) & 0xFF) / 255.0f)
#define MAX_PRIM_FILES 10
#define FRAME_DELAY_US (2 * 1000 * 1000) /* 2 seconds */
#define DEFAULT_WIN_X 0
#define DEFAULT_WIN_Y 0
#define DEFAULT_WIN_W 500
#define DEFAULT_WIN_H 500

static volatile sig_atomic_t g_quit = 0;

/**
 * @brief SIGINT/SIGTERM handler — requests graceful shutdown.
 * @param sig Signal number (unused).
 */
static void quit_handler(int sig)
{
	(void)sig;
	g_quit = 1;
}

/* ── Parsed primitive ─────────────────────────────────────────────── */

struct parsed_prim
{
	uint32_t topology;
	uint32_t fill;
	float color[4];
	float size;
	float *verts; /* dynamically allocated */
	int nverts;
	int verts_cap; /* allocated capacity */
};

/* ── Fullscreen quad for background clear ─────────────────────────── */

static const float verts_fullscreen[] = {
	-1.0f, -1.0f, 1.0f, -1.0f, -1.0f, 1.0f, 1.0f, 1.0f,
};

/**
 * @brief Map a GL topology name to a _3DPRIM_* hardware constant
 *
 * @param name Topology string (e.g. "GL_TRIANGLES"), case-insensitive
 * @param out  Receives the _3DPRIM_* constant on success
 * @return 0 on success, -1 if the name is not recognized
 */
static int parse_topology(const char *name, uint32_t *out)
{
	static const struct
	{
		const char *str;
		uint32_t val;
	} map[] = {
		{"GL_POINTS", _3DPRIM_POINTLIST},	 {"GL_LINES", _3DPRIM_LINELIST},	{"GL_LINE_STRIP", _3DPRIM_LINESTRIP},
		{"GL_LINE_LOOP", _3DPRIM_LINELOOP},	 {"GL_TRIANGLES", _3DPRIM_TRILIST}, {"GL_TRIANGLE_STRIP", _3DPRIM_TRISTRIP},
		{"GL_TRIANGLE_FAN", _3DPRIM_TRIFAN},
	};

	for (int i = 0; i < (int)(sizeof(map) / sizeof(map[0])); i++) {
		if (strcasecmp(name, map[i].str) == 0) {
			*out = map[i].val;
			return 0;
		}
	}
	return -1;
}

/* ── Parsed primitive list (dynamic) ───────────────────────────────── */

struct prim_list
{
	struct parsed_prim *items;
	int count;
	int cap;
};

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

/**
 * @brief Initialize a primitive list to empty state
 *
 * @param pl Primitive list to initialize
 */
static void prim_list_init(struct prim_list *pl)
{
	pl->items = NULL;
	pl->count = 0;
	pl->cap = 0;
}

/**
 * @brief Free all primitives and vertex data in a primitive list
 *
 * @param pl Primitive list to free; reset to empty state on return
 */
static void prim_list_free(struct prim_list *pl)
{
	for (int i = 0; i < pl->count; i++)
		free(pl->items[i].verts);
	free(pl->items);
	prim_list_init(pl);
}

/**
 * @brief Append a new primitive slot to the list, growing if needed
 *
 * @param pl Primitive list
 * @return Pointer to the new (zeroed, white-colored) primitive, or NULL on OOM
 */
static struct parsed_prim *prim_list_add(struct prim_list *pl)
{
	if (pl->count >= pl->cap) {
		int newcap = pl->cap ? pl->cap * 2 : 16;
		struct parsed_prim *tmp = realloc(pl->items, newcap * sizeof(*tmp));
		if (!tmp)
			return NULL;
		pl->items = tmp;
		pl->cap = newcap;
	}
	struct parsed_prim *pp = &pl->items[pl->count];
	memset(pp, 0, sizeof(*pp));
	pp->color[0] = 1.0f;
	pp->color[1] = 1.0f;
	pp->color[2] = 1.0f;
	pp->color[3] = 1.0f;
	return pp;
}

/**
 * @brief Append a vertex to a parsed primitive, growing the array if needed
 *
 * @param pp Parsed primitive
 * @param x  NDC x coordinate (-1.0 to 1.0)
 * @param y  NDC y coordinate (-1.0 to 1.0)
 * @return 0 on success, -1 on allocation failure
 */
static int prim_add_vertex(struct parsed_prim *pp, float x, float y)
{
	if (pp->nverts >= pp->verts_cap) {
		int newcap = pp->verts_cap ? pp->verts_cap * 2 : 32;
		float *tmp = realloc(pp->verts, newcap * 2 * sizeof(float));
		if (!tmp)
			return -1;
		pp->verts = tmp;
		pp->verts_cap = newcap;
	}
	pp->verts[pp->nverts * 2 + 0] = x;
	pp->verts[pp->nverts * 2 + 1] = y;
	pp->nverts++;
	return 0;
}

/**
 * @brief Parse a .prim file and append its primitives to a list
 *
 * @param path Filesystem path to the .prim file
 * @param pl   Primitive list to append to
 * @return 0 on success, -1 on error
 */
static int parse_file(const char *path, struct prim_list *pl)
{
	FILE *fp = fopen(path, "r");
	char line[512];
	struct parsed_prim *cur = NULL;

	if (!fp) {
		(void)dprintf(STDERR_FILENO, "ERROR: cannot open '%s': %s\n", path, IEGD_TEST_STRERR(errno));
		return -1;
	}

	while (fgets(line, sizeof(line), fp)) {
		/* Strip leading whitespace */
		char *p = line;
		while (*p && isspace((unsigned char)*p))
			p++;

		/* Skip comments and blank lines */
		if (*p == '#' || *p == '\0' || *p == '\n')
			continue;

		if (strncmp(p, "primitive", 9) == 0 && isspace((unsigned char)p[9])) {
			if (cur) {
				(void)dprintf(STDERR_FILENO, "ERROR: %s: nested 'primitive' (missing 'end')\n", path);
				free(cur->verts);
				fclose(fp);
				return -1;
			}
			cur = prim_list_add(pl);
			if (!cur) {
				(void)dprintf(STDERR_FILENO, "ERROR: out of memory\n");
				fclose(fp);
				return -1;
			}

			/* Parse: primitive <type> [fill <mode>] [color <r g b a>] [size <px>] */
			char topo_str[64];
			p += 9;
			if (sscanf(p, "%63s", topo_str) != 1) {
				(void)dprintf(STDERR_FILENO, "ERROR: %s: missing topology after 'primitive'\n", path);
				free(cur->verts);
				fclose(fp);
				return -1;
			}
			if (parse_topology(topo_str, &cur->topology) < 0) {
				(void)dprintf(STDERR_FILENO, "ERROR: %s: unknown topology '%s'\n", path, topo_str);
				free(cur->verts);
				fclose(fp);
				return -1;
			}
			/* Advance past topology word */
			p = strstr(p, topo_str);
			if (p)
				p += strlen(topo_str);

			/* Parse optional keywords */
			while (p && *p) {
				while (*p && isspace((unsigned char)*p))
					p++;
				if (*p == '\0' || *p == '\n')
					break;

				if (strncmp(p, "fill", 4) == 0 && isspace((unsigned char)p[4])) {
					char mode[32];
					p += 4;
					if (sscanf(p, "%31s", mode) == 1) {
						if (strcasecmp(mode, "wireframe") == 0)
							cur->fill = PRIM_FILL_WIREFRAME;
						else if (strcasecmp(mode, "solid") == 0)
							cur->fill = PRIM_FILL_SOLID;
						else
							(void)dprintf(STDERR_FILENO, "WARNING: %s: unknown fill mode '%s', using solid\n", path,
										  mode);
						p = strstr(p, mode);
						if (p)
							p += strlen(mode);
					}
				} else if (strncmp(p, "color", 5) == 0 && isspace((unsigned char)p[5])) {
					p += 5;
					int nc = sscanf(p, "%f %f %f %f", &cur->color[0], &cur->color[1], &cur->color[2], &cur->color[3]);
					if (nc > 0 && nc < 4)
						(void)dprintf(STDERR_FILENO, "WARNING: %s: color has %d component(s), expected 4\n", path, nc);
					/* Skip past only the successfully parsed floats */
					for (int skip = 0; skip < nc && *p; skip++) {
						while (*p && isspace((unsigned char)*p))
							p++;
						while (*p && !isspace((unsigned char)*p))
							p++;
					}
				} else if (strncmp(p, "size", 4) == 0 && isspace((unsigned char)p[4])) {
					p += 4;
					if (sscanf(p, "%f", &cur->size) == 1) {
						while (*p && isspace((unsigned char)*p))
							p++;
						while (*p && !isspace((unsigned char)*p))
							p++;
					} else {
						(void)dprintf(STDERR_FILENO, "WARNING: %s: missing or invalid value after 'size'\n", path);
					}
				} else {
					char unknown[64];
					if (sscanf(p, "%63s", unknown) == 1)
						(void)dprintf(STDERR_FILENO,
									  "WARNING: %s: unknown primitive keyword '%s', skipping rest of line\n", path,
									  unknown);
					break;
				}
			}
			continue;
		}

		if (strncmp(p, "vertex", 6) == 0 && isspace((unsigned char)p[6])) {
			if (!cur) {
				(void)dprintf(STDERR_FILENO, "ERROR: %s: 'vertex' outside 'primitive' block\n", path);
				fclose(fp);
				return -1;
			}
			float x = 0.0f, y = 0.0f;
			if (sscanf(p + 6, "%f %f", &x, &y) != 2) {
				(void)dprintf(STDERR_FILENO, "ERROR: %s: bad vertex line: %s", path, line);
				free(cur->verts);
				fclose(fp);
				return -1;
			}
			if (prim_add_vertex(cur, x, y) < 0) {
				(void)dprintf(STDERR_FILENO, "ERROR: out of memory\n");
				free(cur->verts);
				fclose(fp);
				return -1;
			}
			continue;
		}

		if (strncmp(p, "end", 3) == 0 && (p[3] == '\0' || p[3] == '\n' || isspace((unsigned char)p[3]))) {
			if (!cur) {
				(void)dprintf(STDERR_FILENO, "ERROR: %s: 'end' without 'primitive'\n", path);
				fclose(fp);
				return -1;
			}
			if (cur->nverts == 0) {
				(void)dprintf(STDERR_FILENO, "WARNING: %s: primitive with 0 vertices, skipping\n", path);
				free(cur->verts);
				/* Don't count it — reuse the slot */
			} else {
				pl->count++;
			}
			cur = NULL;
			continue;
		}

		(void)dprintf(STDERR_FILENO, "WARNING: %s: unknown line: %s", path, line);
	}

	if (cur) {
		(void)dprintf(STDERR_FILENO, "ERROR: %s: unterminated primitive (missing 'end')\n", path);
		free(cur->verts);
		fclose(fp);
		return -1;
	}

	fclose(fp);
	return 0;
}

/* ── GPUVM helpers ───────────────────────────────────────────────────── */

struct gpuvm
{
	uint32_t handle;
	uint32_t size;
	uint64_t gpu;
};

/**
 * @brief Allocate a GPUVM via the IEGD driver
 *
 * @param fd   File descriptor for the IEGD device
 * @param size Buffer size in bytes
 * @param flags IEGD_ALLOC_* flags (e.g. IEGD_ALLOC_BIND for long-lived buffers)
 * @return Allocated GPUVM, or NULL on failure
 */
static struct gpuvm *alloc_gpuvm(int fd, uint32_t size, uint32_t flags)
{
	struct iegd_alloc_gpuvm a = {.size = size, .vma_alignment = 4096, .flags = flags};
	struct gpuvm *b = calloc(1, sizeof(*b));

	if (!b)
		return NULL;
	if (ioctl(fd, IEGD_IOCTL_ALLOC_GPUVM, &a) < 0) {
		free(b);
		return NULL;
	}
	b->handle = a.handle;
	b->gpu = a.gpu_addr;
	b->size = size;
	return b;
}

/**
 * @brief Free a GPUVM
 *
 * @param fd File descriptor for the IEGD device
 * @param b  GPUVM to free
 */
static void free_gpuvm(int fd, struct gpuvm *b)
{
	struct iegd_close_gpuvm h = {.handle = b->handle};

	ioctl(fd, IEGD_IOCTL_CLOSE_GPUVM, &h);
	free(b);
}

/**
 * @brief Map a GPUVM into userspace
 *
 * @param fd File descriptor for the IEGD device
 * @param b  GPUVM to map
 * @return CPU pointer to the mapped region, or NULL on failure
 */
static void *map_gpuvm(int fd, struct gpuvm *b)
{
	void *p = mmap(NULL, b->size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)b->handle);
	return (p == MAP_FAILED) ? NULL : p;
}

/**
 * @brief Check if a key has been pressed (non-blocking)
 *
 * Polls stdin for input without blocking.
 *
 * @return 1 if a key was pressed, 0 otherwise
 */
static int key_pressed(void)
{
	if (!isatty(STDIN_FILENO)) {
		return 0;
	}
	struct pollfd pfd = {.fd = STDIN_FILENO, .events = POLLIN};
	return poll(&pfd, 1, 0) > 0;
}

/**
 * @brief Discover up to MAX_PRIM_FILES .prim files in the given directory
 *
 * @param dir_path  Directory to search
 * @param paths     Output array of full paths (caller must free each entry)
 * @return Number of files found (0..MAX_PRIM_FILES)
 */
static int discover_prim_files(const char *dir_path, char *paths[MAX_PRIM_FILES])
{
	DIR *d = opendir(dir_path);
	int count = 0;

	if (!d) {
		return 0;
	}

	struct dirent *ent = NULL;
	while ((ent = readdir(d)) != NULL && count < MAX_PRIM_FILES) { // NOLINT(concurrency-mt-unsafe)
		const char *name = ent->d_name;
		size_t len = strlen(name);

		if (len < 6 || strcmp(name + len - 5, ".prim") != 0) {
			continue;
		}

		char full[PATH_MAX];
		if (iegd_test_join_path_bounded(full, sizeof(full), dir_path, name) < 0) {
			continue;
		}
		paths[count] = strdup(full);
		if (paths[count]) {
			count++;
		}
	}
	closedir(d);

	/* Sort alphabetically for deterministic order */
	for (int i = 0; i < count - 1; i++) {
		for (int j = i + 1; j < count; j++) {
			if (strcmp(paths[i], paths[j]) > 0) {
				char *tmp = paths[i];
				paths[i] = paths[j];
				paths[j] = tmp;
			}
		}
	}

	return count;
}

/**
 * @brief Submit a batch buffer for GPU execution
 *
 * @param fd        File descriptor for the IEGD device
 * @param bb        Batch buffer GPUVM
 * @param fb_handle Framebuffer GPUVM handle (declared as a dependency)
 * @param eq_id     Execution queue ID
 * @param seqno_out Receives the submission sequence number
 * @return 0 on success, -1 on failure
 */
static int submit_batch(int fd, struct gpuvm *bb, uint32_t fb_handle, uint32_t eq_id, uint32_t *seqno_out)
{
	uint32_t handles[2] = {fb_handle, bb->handle};
	uint32_t count = (fb_handle == bb->handle) ? 1 : 2;
	struct iegd_exec_batchbuffer ex = {
		.batch_handles = (uintptr_t)&bb->handle,
		.num_batchbuffers = 1,
		.exec_queue_id = eq_id,
		.gpuvm_handles = (uintptr_t)handles,
		.gpuvm_handle_count = count,
	};
	if (ioctl(fd, IEGD_IOCTL_EXEC_BATCHBUFFER, &ex) < 0) {
		(void)dprintf(STDERR_FILENO, "ERROR: EXEC_BATCHBUFFER: %s\n", IEGD_TEST_STRERR(errno));
		return -1;
	}
	*seqno_out = ex.seqno;
	return 0;
}

/* ══════════════════════════════════════════════════════════════════ */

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
	struct iegd_display_info disp;
	struct local_fb_info fbs[2];
	int front_fb_index;
};

/**
 * @brief Entry point for the IEGD 3D primitive auto-discovery renderer
 *
 * Discovers .prim files in the executable's directory, renders them
 * one at a time with a 2-second delay, looping until a key is pressed.
 *
 * @param argc Argument count (unused)
 * @param argv argv[0] used to locate .prim files
 * @return 0 on success, 1 on error
 */
int main(int argc, char *argv[])
{
	struct prim_list prim_sets[MAX_PRIM_FILES];
	struct render_display displays[MAX_OUTPUT_DISPLAYS] = {0};
	int display_count = 0;
	int fd = -1, eq_id = -1, ret = 1;
	char *prim_files[MAX_PRIM_FILES] = {0};
	int nfiles = 0;
	int nloaded = 0;
	struct termios orig_tio, raw_tio;
	int window = 0;
	int use_prism = 0;
	int win_x = DEFAULT_WIN_X, win_y = DEFAULT_WIN_Y;
	int win_w = DEFAULT_WIN_W, win_h = DEFAULT_WIN_H;

	/* Prism state */
	struct prism_client pc;
	prism_client_init(&pc);
	for (int i = 0; i < MAX_PRIM_FILES; i++) {
		prim_list_init(&prim_sets[i]);
	}

	char target_display[IEGD_DISPLAY_NAME_LEN] = {0};

	/* Parse command line: [-d display] [x y w h] */
	int pos_args[4];
	int npos = 0;
	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], "-d") == 0 && i + 1 < argc) {
			snprintf(target_display, sizeof(target_display), "%s", argv[++i]);
		} else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
			printf("Usage: %s [-h|--help] [-d display] [x y w h]\n\n", argv[0]);
			printf("Render GL 3D primitives from .prim files found in the\n");
			printf("executable's directory, cycling with a 2-second delay.\n\n");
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
		win_w = pos_args[2];
		win_h = pos_args[3];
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

	/* Resolve directory containing the executable */
	char exe_dir[PATH_MAX];
	{
		char exe_path[PATH_MAX];
		ssize_t len = readlink("/proc/self/exe", exe_path, sizeof(exe_path) - 1);
		if (len <= 0) {
			(void)dprintf(STDERR_FILENO, "ERROR: cannot resolve executable path\n");
			return 1;
		}
		exe_path[len] = '\0';
		/* Strip filename to get directory */
		char *slash = strrchr(exe_path, '/');
		if (slash)
			*slash = '\0';
		strncpy(exe_dir, exe_path, sizeof(exe_dir) - 1);
		exe_dir[sizeof(exe_dir) - 1] = '\0';
	}

	nfiles = discover_prim_files(exe_dir, prim_files);
	if (nfiles == 0) {
		(void)dprintf(STDERR_FILENO, "No .prim files found in %s\n", exe_dir);
		return 1;
	}

	printf("IEGD 3D Primitive Renderer\n");
	printf("==========================\n\n");
	printf("Found %d .prim file(s) in %s\n", nfiles, exe_dir);
	for (int i = 0; i < nfiles; i++) {
		printf("  [%d] %s\n", i, prim_files[i]);
	}

	/* Parse all primitive files once at startup and cache results. */
	for (int i = 0; i < nfiles; i++) {
		if (parse_file(prim_files[i], &prim_sets[i]) < 0) {
			(void)dprintf(STDERR_FILENO, "WARNING: skipping malformed primitive file '%s'\n", prim_files[i]);
			prim_list_free(&prim_sets[i]);
			free(prim_files[i]);
			prim_files[i] = NULL;
			continue;
		}
		if (prim_sets[i].count == 0) {
			(void)dprintf(STDERR_FILENO, "WARNING: primitive file '%s' has no drawable primitives\n", prim_files[i]);
			prim_list_free(&prim_sets[i]);
			free(prim_files[i]);
			prim_files[i] = NULL;
			continue;
		}

		/* Keep only valid loaded files/sets contiguous for runtime rotation. */
		if (i != nloaded) {
			prim_sets[nloaded] = prim_sets[i];
			prim_list_init(&prim_sets[i]);
			prim_files[nloaded] = prim_files[i];
			prim_files[i] = NULL;
		}
		nloaded++;
	}

	if (nloaded == 0) {
		(void)dprintf(STDERR_FILENO, "ERROR: no valid .prim files loaded\n");
		goto out;
	}
	nfiles = nloaded;

	printf("Loaded %d valid primitive file(s).\n", nloaded);
	printf("\nLooping with 2s delay. Press any key to stop.\n\n");

	/* Put terminal in raw mode for non-blocking key detection */
	if (isatty(STDIN_FILENO)) {
		tcgetattr(STDIN_FILENO, &orig_tio);
		raw_tio = orig_tio;
		raw_tio.c_lflag &= ~(ICANON | ECHO);
		tcsetattr(STDIN_FILENO, TCSANOW, &raw_tio);
	}

	/* Open device */
	fd = open("/dev/iegd", O_RDWR);
	if (fd < 0) {
		(void)dprintf(STDERR_FILENO, "ERROR: open /dev/iegd: %s\n", IEGD_TEST_STRERR(errno));
		if (isatty(STDIN_FILENO)) {
			tcsetattr(STDIN_FILENO, TCSANOW, &orig_tio);
		}
		for (int i = 0; i < nfiles; i++)
			free(prim_files[i]);
		return 1;
	}

	/* Catch SIGINT/SIGTERM so cleanup (incl. Prism UNREGISTER) runs */
	signal(SIGINT, quit_handler);
	signal(SIGTERM, quit_handler);

	/* Gen12/TGL uses different 3D command encodings and a different solid-color
	 * EU kernel than Xe2; select the Gen12 path for this process's batches and
	 * use the platform default compositor tiling (Tile-Y on TGL, Tile-4 on Xe2). */
	enum iegd_test_platform plat = iegd_platform_from_fd(fd);
	uint32_t prism_req_tiling = iegd_caps_default_tiling(iegd_caps_from_fd(fd));
	if (plat == IEGD_TEST_PLATFORM_TGL) {
		bb_set_gen12(1);
	}
	printf("Platform: %s\n", iegd_name_from_fd(fd));

	/* ── Try Prism compositor — if available, use window mode ─── */
	if (prism_connect(fd, &pc, "prim", win_x, win_y, win_w, win_h, prism_req_tiling, 0, target_display) == 0) {
		use_prism = 1;
		window = 1;
		printf("Prism compositor detected, connected (id=%u)\n", pc.id);
	} else {
		printf("  Prism not running, using display mode\n");
	}

	printf("Mode: %s\n", window ? "window" : "display");
	if (window) {
		printf("  window: x=%d y=%d w=%d h=%d\n", win_x, win_y, win_w, win_h);
	}

	/* Framebuffer setup */
	if (use_prism) {
		/*
		 * Prism mode: render to shared buffers.
		 * Set fbs[0] dimensions to window size (for build_primitive_start).
		 */
		displays[0].fbs[0].width = (uint32_t)win_w;
		displays[0].fbs[0].height = (uint32_t)win_h;
		displays[0].fbs[0].stride = pc.buf_stride;
		displays[0].fbs[0].size = pc.buf_size;
		displays[0].fbs[0].tiling = pc.buf_tiling;
		displays[0].fbs[0].gpu_addr = pc.bufs_alloc[0].gpu_addr;
		displays[0].fbs[0].handle = pc.bufs_alloc[0].handle;
		displays[0].fbs[1] = displays[0].fbs[0];
		displays[0].front_fb_index = 0;
		display_count = 1;
		printf("Prism window: %ux%u (rendering to shared buffers)\n", displays[0].fbs[0].width,
			   displays[0].fbs[0].height);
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
			printf("Output display: %s (index %u)%s\n", rdisp->disp.display_name, rdisp->disp.display_index,
				   target_display[0] != '\0' ? "" : " [default/all enabled]");

			for (int i = 0; i < 2; i++) {
				struct iegd_alloc_gpuvm scan_alloc = {
					.size = 0, /* ignored for IEGD_ALLOC_SCANOUT */
					.vma_alignment = 1,
					.flags = IEGD_ALLOC_SCANOUT,
				};
				snprintf(scan_alloc.display_name, sizeof(scan_alloc.display_name), "%s", rdisp->disp.display_name);

				if (ioctl(fd, IEGD_IOCTL_ALLOC_GPUVM, &scan_alloc) < 0) {
					int saved_errno = errno;
					if (saved_errno == EACCES) {
						(void)dprintf(STDERR_FILENO,
									  "ERROR: ALLOC_GPUVM(SCANOUT)[%d]: not the display owner "
									  "(another process holds scanout/page-flip permission)\n",
									  i);
						ret = 0;
					} else {
						(void)dprintf(STDERR_FILENO, "ERROR: ALLOC_GPUVM(SCANOUT)[%d]: %s\n", i,
									  IEGD_TEST_STRERR(saved_errno));
					}
					goto out;
				}

				rdisp->fbs[i].width = rdisp->disp.width;
				rdisp->fbs[i].height = rdisp->disp.height;
				rdisp->fbs[i].stride = rdisp->disp.stride;
				rdisp->fbs[i].size = scan_alloc.size;
				rdisp->fbs[i].tiling = rdisp->disp.tiling;
				rdisp->fbs[i].gpu_addr = scan_alloc.gpu_addr;
				rdisp->fbs[i].handle = scan_alloc.handle;
			}

			rdisp->front_fb_index = 0;
			printf("FB: %ux%u stride=%u tiling=%u (display mode, dynamic scanout)\n", rdisp->fbs[0].width,
				   rdisp->fbs[0].height, rdisp->fbs[0].stride, rdisp->fbs[0].tiling);
		}
	} /* end FB setup */

	/* Create render exec queue */
	{
		struct iegd_exec_queue_create qc = {
			.engine_class = IEGD_ENGINE_CLASS_RENDER,
			.num_batchbuffers = 1,
		};
		if (ioctl(fd, IEGD_IOCTL_EXEC_QUEUE_CREATE, &qc) < 0) {
			(void)dprintf(STDERR_FILENO, "ERROR: EXEC_QUEUE_CREATE: %s\n", IEGD_TEST_STRERR(errno));
			goto out;
		}
		eq_id = qc.exec_queue_id;
	}

	/* ── Continuous frame loop ────────────────────────────────── */
	int fi = 0; /* current file index */
	int loop_count = 0;

	while (!g_quit && !key_pressed()) {
		struct prim_list *active = &prim_sets[fi];
		int prism_buf_idx = -1;

		/* 1) Use cached primitives loaded at startup. */
		if (active->count == 0) {
			goto next_file;
		}

		/* 2) Render all primitives for each active display target */
		int loop_displays = use_prism ? 1 : display_count;
		for (int d = 0; d < loop_displays; d++) {
			struct local_fb_info fb;
			int pi = 0, total_drawn = 0, batch_num = 0;
			uint32_t last_seqno = 0;

			if (use_prism) {
				int rc = prism_next_buffer(&pc, &prism_buf_idx);
				if (rc == 1) {
					usleep(1000);
					continue;
				}

				fb.width = (uint32_t)win_w;
				fb.height = (uint32_t)win_h;
				fb.stride = pc.buf_stride;
				fb.size = pc.buf_size;
				fb.gpu_addr = pc.bufs_alloc[prism_buf_idx].gpu_addr;
				fb.handle = pc.bufs_alloc[prism_buf_idx].handle;
				fb.tiling = pc.buf_tiling;
			} else {
				fb = displays[d].fbs[1 - displays[d].front_fb_index];
			}

			while (pi < active->count) {
				struct gpuvm *bb = NULL;
				uint32_t *map = NULL;
				struct primitive_ctx ctx;
				int rc = 0, drawn = 0;

				bb = alloc_gpuvm(fd, BB_SIZE, 0);
				if (!bb) {
					(void)dprintf(STDERR_FILENO, "ERROR: alloc_gpuvm failed\n");
					goto out;
				}
				map = map_gpuvm(fd, bb);
				if (!map) {
					(void)dprintf(STDERR_FILENO, "ERROR: mmap failed\n");
					free_gpuvm(fd, bb);
					goto out;
				}

				rc = build_primitive_start(&ctx, map, bb->gpu, BB_SIZE, fb.gpu_addr, fb.width, fb.height, fb.stride,
										   iegd_tiling_to_tilemode(fb.tiling));
				if (rc < 0) {
					(void)dprintf(STDERR_FILENO, "ERROR: build_primitive_start failed\n");
					munmap(map, bb->size);
					free_gpuvm(fd, bb);
					goto out;
				}

				if (batch_num == 0) {
					rc = build_primitive(&ctx, &(struct primitive_draw){
												   .topology = _3DPRIM_TRISTRIP,
												   .verts = verts_fullscreen,
												   .nverts = 4,
												   .color = {BG_R, BG_G, BG_B, BG_A},
												   .has_color = 1,
											   });
					if (rc < 0) {
						(void)dprintf(STDERR_FILENO, "ERROR: background clear failed\n");
						munmap(map, bb->size);
						free_gpuvm(fd, bb);
						goto out;
					}
				}

				while (pi < active->count) {
					struct parsed_prim *pp = &active->items[pi];

					rc = build_primitive(&ctx, &(struct primitive_draw){
												   .topology = pp->topology,
												   .verts = pp->verts,
												   .nverts = (uint32_t)pp->nverts,
												   .color = {pp->color[0], pp->color[1], pp->color[2], pp->color[3]},
												   .fill = pp->fill,
												   .size = pp->size,
												   .has_color = 1,
											   });
					if (rc < 0) {
						break;
					}
					pi++;
					drawn++;
				}

				if (drawn == 0) {
					(void)dprintf(STDERR_FILENO, "ERROR: primitive %d (%u verts) too large for batch buffer\n", pi,
								  active->items[pi].nverts);
					munmap(map, bb->size);
					free_gpuvm(fd, bb);
					goto out;
				}

				rc = build_primitive_end(&ctx);
				if (rc < 0) {
					(void)dprintf(STDERR_FILENO, "ERROR: build_primitive_end failed\n");
					munmap(map, bb->size);
					free_gpuvm(fd, bb);
					goto out;
				}

				total_drawn += drawn;
				munmap(map, bb->size);

				if (submit_batch(fd, bb, fb.handle, (uint32_t)eq_id, &last_seqno) < 0) {
					free_gpuvm(fd, bb);
					goto out;
				}
				free_gpuvm(fd, bb);
				batch_num++;
			}

			{
				struct iegd_wait_seqno wait = {
					.exec_queue_id = (uint32_t)eq_id,
					.seqno = last_seqno,
					.timeout_ns = 5LL * 1000000000LL,
				};
				if (ioctl(fd, IEGD_IOCTL_WAIT_SEQNO, &wait) < 0) {
					if (errno == ETIME) {
						(void)dprintf(STDERR_FILENO, "ERROR: IEGD_IOCTL_WAIT_SEQNO timed out (GPU hang?): %s\n",
									  IEGD_TEST_STRERR(errno));
					} else {
						(void)dprintf(STDERR_FILENO, "ERROR: IEGD_IOCTL_WAIT_SEQNO: %s\n", IEGD_TEST_STRERR(errno));
					}
					goto out;
				}
			}

			if (use_prism) {
				if (prism_commit_buffer(&pc, prism_buf_idx) < 0) {
					goto out;
				}
			} else {
				struct iegd_page_flip flip = {.handle = fb.handle, .flags = 0};
				struct iegd_page_flip_wait flip_wb = {.pipe = 0, .flags = IEGD_PAGE_FLIP_QUERY, .sequence = 0};
				snprintf(flip.display_name, sizeof(flip.display_name), "%s", displays[d].disp.display_name);
				snprintf(flip_wb.display_name, sizeof(flip_wb.display_name), "%s", displays[d].disp.display_name);

				if (ioctl(fd, IEGD_IOCTL_WAIT_PAGE_FLIP, &flip_wb) < 0) {
					(void)dprintf(STDERR_FILENO, "ERROR: WAIT_PAGE_FLIP query: %s\n", IEGD_TEST_STRERR(errno));
					goto out;
				}
				flip_wb.flags = 0;
				if (ioctl(fd, IEGD_IOCTL_PAGE_FLIP, &flip) < 0) {
					(void)dprintf(STDERR_FILENO, "ERROR: PAGE_FLIP: %s\n", IEGD_TEST_STRERR(errno));
					goto out;
				}
				{
					int r = 0;
					do {
						r = ioctl(fd, IEGD_IOCTL_WAIT_PAGE_FLIP, &flip_wb);
					} while (r < 0 && errno == EINTR);
					if (r < 0) {
						(void)dprintf(STDERR_FILENO, "ERROR: WAIT_PAGE_FLIP: %s\n", IEGD_TEST_STRERR(errno));
						goto out;
					}
				}
				displays[d].front_fb_index = 1 - displays[d].front_fb_index;
			}
		}

	next_file:
		/* Advance to next file, wrap around */
		fi++;
		if (fi >= nfiles) {
			fi = 0;
			loop_count++;
		}

		/* Wait 2 seconds, checking for keypress every 50ms */
		{
			int elapsed = 0;
			while (elapsed < FRAME_DELAY_US) {
				if (g_quit || key_pressed()) {
					goto done;
				}
				usleep(50000);
				elapsed += 50000;
			}
		}
	}

done:
	printf("\nDone. (%d full loops)\n", loop_count);
	ret = 0;

out:
	if (isatty(STDIN_FILENO)) {
		tcsetattr(STDIN_FILENO, TCSANOW, &orig_tio);
	}
	for (int i = 0; i < MAX_PRIM_FILES; i++) {
		prim_list_free(&prim_sets[i]);
	}

	/* Prism cleanup */
	if (use_prism) {
		prism_disconnect(fd, &pc);
	} else {
		for (int d = 0; d < display_count; d++) {
			for (int i = 0; i < 2; i++) {
				if (displays[d].fbs[i].handle) {
					struct iegd_close_gpuvm h = {.handle = displays[d].fbs[i].handle};
					ioctl(fd, IEGD_IOCTL_CLOSE_GPUVM, &h);
				}
			}
		}
	}

	if (eq_id >= 0) {
		struct iegd_exec_queue_destroy qd = {.exec_queue_id = (uint32_t)eq_id};
		ioctl(fd, IEGD_IOCTL_EXEC_QUEUE_DESTROY, &qd);
	}
	close(fd);
	for (int i = 0; i < nfiles; i++) {
		free(prim_files[i]);
	}
	return ret;
}
