/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 *
 * multi-thread-bouncing-ball-cpu.c
 *
 * Multi-threaded equivalent of test_bouncingballs.sh.
 *
 * The shell script launches N separate processes, each running bouncingballs.
 * Those processes coordinate via a file lock: only one process draws at a
 * time, and the lowest PID is responsible for clearing the screen and
 * issuing PAGE_FLIP each frame.
 *
 * This program replaces all N processes with N worker threads inside a
 * single process, eliminating the file-lock / PID-tracking machinery and
 * guaranteeing that exactly ONE thread (the dedicated flip thread) ever
 * calls PAGE_FLIP or WAIT_PAGE_FLIP.
 *
 * Per-frame sequence
 * ------------------
 *   flip thread : QUERY (snapshot completed_seq)
 *                 → clear back buffer
 *                 → wake all worker threads
 *                 → wait for all workers to finish
 *                 → PAGE_FLIP  (PLANE_SURF written now, latched at next vblank)
 *                 → WAIT_PAGE_FLIP (blocks until ISR fires, back buffer is safe again)
 *                 → swap current_back
 *
 *   worker thread: wait for "new frame" signal (frame_id advanced)
 *                 → update_ball + draw_circle (serialised via frame_mutex)
 *                 → notify flip thread when done
 *
 * Usage
 * -----
 *   ./multi-thread-bouncing-ball-cpu [N] [BALLS] [SAME] [X Y W H]
 *   (example: sudo ./multi-thread-bouncing-ball-cpu 14 100 1)
 *   (window:  sudo ./multi-thread-bouncing-ball-cpu 5 50 0 200 200 800 600)
 *
 *   N     worker threads  (default 5, max 16)
 *   BALLS balls per thread (default 50, max 100)
 *   SAME  1 = all threads share one colour, 0 = per-thread random (default 0)
 *   X Y W H  window position and size (default 100 100 640 480)
 *
 *   If the Prism compositor is running, the program auto-registers as a
 *   window using triple-buffered shared GPUVMs at (X,Y,W,H).
 *   Otherwise it runs in full-screen display mode (X Y W H are ignored).
 */

#define _GNU_SOURCE

#include <stdio.h>
#include <stdlib.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <errno.h>
#include <string.h>
#include <stdint.h>
#include <stddef.h>
#include <math.h>
#include <time.h>
#include <termios.h>
#include <sys/select.h>
#include <sys/random.h>
#include <signal.h>
#include <pthread.h>
#include <stdatomic.h>
#include <mqueue.h>
#include <libgen.h>
#include <limits.h>
#include "iegd_ioctl.h"
#include "debug.h"
#define STB_IMAGE_IMPLEMENTATION
#include "stb_image.h"
#include "iegd_test_err.h"
#include "iegd_tiles_helper.h"
#include "iegd_platform_helper.h"
#define PRISM_CLIENT_IMPLEMENTATION
#include "iegd_prism_client.h"

#define MAX_INSTANCES 16
#define MAX_BALLS 100
#define DEFAULT_INSTANCES 5
#define DEFAULT_BALLS 50
#define DEFAULT_WIN_X 100
#define DEFAULT_WIN_Y 100
#define DEFAULT_WIN_W 640
#define DEFAULT_WIN_H 480

/* =========================================================================
 * Global display state — set up by main(), read-only by threads after launch
 * ========================================================================= */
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

static int g_fd = -1;
static struct iegd_display_info g_displays[MAX_OUTPUT_DISPLAYS];
static int g_display_count = 0;
static uint32_t g_gpuvm_handles[MAX_OUTPUT_DISPLAYS][2];
static void *g_fb_maps[MAX_OUTPUT_DISPLAYS][2];
static int g_current_back[MAX_OUTPUT_DISPLAYS];
static struct iegd_page_flip_wait g_flip_waits[MAX_OUTPUT_DISPLAYS];
static uint32_t *g_original_fbs[MAX_OUTPUT_DISPLAYS];
static uint32_t *g_scratch_pixels;
static uint32_t *g_pixels; /* current render target: g_scratch_pixels
							* in display mode, g_pc.bufs_map[] in Prism mode */
static int g_stride_pixels;
static uint32_t g_fb_tiling;		   /* IEGD_TILING_* from GET_DISPLAY_INFO */
static int g_draw_w, g_draw_h;		   /* ball physics bounds   */
static int g_draw_x_off, g_draw_y_off; /* pixel write offset    */

/* Window/Prism mode state — set by main(), read-only by threads */
static int g_use_prism;
static int g_win_w, g_win_h;

/* Prism IPC state */
static struct prism_client g_pc;

/* FPS overlay (written by flip thread only, read by flip thread for rendering) */
static struct fps_digits g_digits; /* digit sprite sheet (160×16, BGRA) */
static uint32_t g_cur_fps;		   /* current FPS, updated every ~1 s   */
static int g_show_fps = 1;		   /* toggle via 'f' key at runtime     */

static void release_scanout_buffers(void)
{
	for (int d = 0; d < g_display_count; d++) {
		size_t fb_size = (size_t)g_displays[d].stride * g_displays[d].height;

		for (int i = 0; i < 2; i++) {
			struct iegd_close_gpuvm free_req = {0};

			if (g_fb_maps[d][i]) {
				munmap(g_fb_maps[d][i], fb_size);
				g_fb_maps[d][i] = NULL;
			}
			if (g_gpuvm_handles[d][i]) {
				free_req.handle = g_gpuvm_handles[d][i];
				ioctl(g_fd, IEGD_IOCTL_CLOSE_GPUVM, &free_req);
				g_gpuvm_handles[d][i] = 0;
			}
		}
		free(g_original_fbs[d]);
		g_original_fbs[d] = NULL;
	}
}

static void restore_scanout_buffers(void)
{
	for (int d = 0; d < g_display_count; d++) {
		struct iegd_display_info *disp = &g_displays[d];
		size_t fb_size = (size_t)disp->stride * disp->height;
		int back_idx = g_current_back[d];
		struct iegd_page_flip_wait wait = {.flags = IEGD_PAGE_FLIP_QUERY, .sequence = 0};
		struct iegd_page_flip flip = {.handle = g_gpuvm_handles[d][back_idx], .flags = 0};
		int wait_ok = 1;

		if (!g_original_fbs[d] || !g_fb_maps[d][back_idx] || !flip.handle) {
			continue;
		}

		memcpy(g_fb_maps[d][back_idx], g_original_fbs[d], fb_size);
		snprintf(wait.display_name, sizeof(wait.display_name), "%s", disp->display_name);
		snprintf(flip.display_name, sizeof(flip.display_name), "%s", disp->display_name);

		if (ioctl(g_fd, IEGD_IOCTL_WAIT_PAGE_FLIP, &wait) < 0) {
			ERR("Warning: exit-time PAGE_FLIP query failed on %s: %s\n", disp->display_name, IEGD_TEST_STRERR(errno));
			wait_ok = 0;
		}
		if (wait_ok) {
			wait.flags = 0;
			if (ioctl(g_fd, IEGD_IOCTL_PAGE_FLIP, &flip) < 0) {
				ERR("Warning: exit-time PAGE_FLIP failed on %s: %s\n", disp->display_name, IEGD_TEST_STRERR(errno));
				wait_ok = 0;
			}
		}
		if (wait_ok && ioctl(g_fd, IEGD_IOCTL_WAIT_PAGE_FLIP, &wait) < 0) {
			ERR("Warning: exit-time WAIT_PAGE_FLIP failed on %s: %s\n", disp->display_name, IEGD_TEST_STRERR(errno));
		}
	}
}

/* =========================================================================
 * Frame synchronisation
 * Protocol (per frame):
 *   flip thread increments g_frame_id, broadcasts g_cond_cleared
 *   workers wait until g_frame_id > their local last_frame, then draw
 *   workers signal g_cond_drawn when g_draw_done == g_n_workers
 *   flip thread wakes from g_cond_drawn, issues PAGE_FLIP + WAIT_PAGE_FLIP
 * ========================================================================= */
static pthread_mutex_t g_frame_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_cond_cleared = PTHREAD_COND_INITIALIZER; /* flip → workers */
static pthread_cond_t g_cond_drawn = PTHREAD_COND_INITIALIZER;	 /* workers → flip  */
static pthread_mutex_t g_rand_mutex = PTHREAD_MUTEX_INITIALIZER; /* protect rand_r() */
static unsigned int g_rand_state = 0;							 /* PRNG state, set in main before threads */
static int g_frame_id = 0;										 /* monotonic; workers track last_frame */
static int g_draw_done = 0;										 /* workers that finished this frame */
static int g_n_workers = 0;										 /* set before any thread is created */

/*
 * Signal handlers may only touch async-signal-safe state.  The handler sets
 * g_signal_exit_requested (sig_atomic_t), and threads mirror that into the
 * atomic g_should_exit flag when they next poll should_exit().
 */
static volatile sig_atomic_t g_signal_exit_requested = 0;
static _Atomic int g_should_exit = 0;

/**
 * @brief Thread-safe check of the global stop flag.
 * @return Non-zero if exit has been requested.
 */
static inline int should_exit(void)
{
	if (g_signal_exit_requested) {
		atomic_store_explicit(&g_should_exit, 1, memory_order_relaxed);
	}

	return atomic_load_explicit(&g_should_exit, memory_order_relaxed);
}

/**
 * @brief Thread-safe request for all threads to exit.
 */
static inline void request_exit(void) { atomic_store_explicit(&g_should_exit, 1, memory_order_relaxed); }

/* =========================================================================
 * Ball (identical to bouncingballs.c)
 * ========================================================================= */
typedef struct
{
	double x, y;
	int prev_x, prev_y;
	int radius;
	double angle;
	int speed;
	uint32_t color;
	int *pixel_offsets;
	int pixel_count;
} Ball;

/* Per-thread argument block */
typedef struct
{
	int thread_id;
	int num_balls;
	int use_same_color;
	uint32_t shared_color;
	Ball *balls;
} WorkerArgs;

/* =========================================================================
 * Signal handler
 * ========================================================================= */
/**
 * @brief SIGINT/SIGTERM handler — requests graceful shutdown.
 * @param signum Signal number (unused).
 */
static void signal_handler(int signum)
{
	(void)signum;
	g_signal_exit_requested = 1;
}

/* =========================================================================
 * Terminal helpers (same as bouncingballs.c)
 * ========================================================================= */
/**
 * @brief Non-blocking check for keyboard input on stdin.
 * @return 1 if a key is available, 0 otherwise.
 */
static int kbhit(void)
{
	if (!isatty(STDIN_FILENO)) {
		return 0;
	}
	struct timeval tv = {0L, 0L};
	fd_set fds;
	FD_ZERO(&fds);
	FD_SET(STDIN_FILENO, &fds);
	if (select(STDIN_FILENO + 1, &fds, NULL, NULL, &tv) > 0) {
		int c = getchar();
		return c == EOF ? 0 : c;
	}
	return 0;
}

/**
 * @brief Switch stdin to non-canonical mode for kbhit detection.
 * @param old_tio Output: saved terminal settings for later restore.
 */
static void set_noncanonical_mode(struct termios *old_tio)
{
	if (!isatty(STDIN_FILENO)) {
		return;
	}
	struct termios new_tio;
	tcgetattr(STDIN_FILENO, old_tio);
	new_tio = *old_tio;
	new_tio.c_lflag &= ~(ICANON | ECHO);
	tcsetattr(STDIN_FILENO, TCSANOW, &new_tio);
}

/**
 * @brief Restore terminal settings saved by set_noncanonical_mode().
 * @param old_tio Previously saved terminal settings.
 */
static void restore_terminal_mode(struct termios *old_tio)
{
	if (!isatty(STDIN_FILENO)) {
		return;
	}
	tcsetattr(STDIN_FILENO, TCSANOW, old_tio);
}

/* =========================================================================
 * Ball helpers (same logic as bouncingballs.c)
 * ========================================================================= */
/**
 * @brief Generate a random integer in [min, max] (inclusive).
 * @param min Lower bound.
 * @param max Upper bound.
 * @return Random value in the specified range.
 */
static int random_range(int min, int max)
{
	pthread_mutex_lock(&g_rand_mutex);
	int result = min + (rand_r(&g_rand_state) % (max - min + 1));
	pthread_mutex_unlock(&g_rand_mutex);
	return result;
}

/**
 * @brief Generate a ball with random position, speed, angle and color.
 * @param screen_width    Drawing area width in pixels.
 * @param screen_height   Drawing area height in pixels.
 * @param use_same_color  If non-zero, use shared_color for the ball.
 * @param shared_color    Color to use when use_same_color is set.
 * @return Newly initialized Ball struct.
 */
static Ball generate_ball(int screen_width, int screen_height, int use_same_color, uint32_t shared_color)
{
	Ball ball = {0};
	ball.radius = random_range(10, 20);
	ball.x = random_range(ball.radius, screen_width - ball.radius);
	ball.y = random_range(ball.radius, screen_height - ball.radius);
	ball.prev_x = (int)(ball.x + 0.5);
	ball.prev_y = (int)(ball.y + 0.5);
	ball.angle = random_range(0, 359);
	ball.speed = random_range(1, 10);

	if (use_same_color) {
		ball.color = shared_color;
	} else {
		uint8_t r = (uint8_t)random_range(0, 255);
		uint8_t g = (uint8_t)random_range(0, 255);
		uint8_t b = (uint8_t)random_range(0, 255);
		ball.color = 0x80000000u | ((uint32_t)r << 16) | ((uint32_t)g << 8) | b;
	}
	return ball;
}

/**
 * @brief Precompute the pixel offsets for a ball's circular shape.
 * @param ball Ball whose pixel_offsets and pixel_count will be filled.
 */
static void precompute_ball_pixels(Ball *ball)
{
	int radius = ball->radius;
	int count = 0;

	for (int y = -radius; y <= radius; y++) {
		for (int x = -radius; x <= radius; x++) {
			if (x * x + y * y <= radius * radius) {
				count++;
			}
		}
	}

	ball->pixel_offsets = malloc(count * 2 * sizeof(int));
	if (!ball->pixel_offsets) {
		ERR("malloc pixel_offsets failed: %s\n", IEGD_TEST_STRERR(errno));
		exit(1); // NOLINT(concurrency-mt-unsafe)
	}
	ball->pixel_count = count;

	int idx = 0;
	for (int y = -radius; y <= radius; y++) {
		for (int x = -radius; x <= radius; x++) {
			if (x * x + y * y <= radius * radius) {
				ball->pixel_offsets[(ptrdiff_t)idx * 2] = x;
				ball->pixel_offsets[(ptrdiff_t)idx * 2 + 1] = y;
				idx++;
			}
		}
	}
}

/**
 * @brief Draw a filled circle for a ball onto a pixel buffer.
 * @param pixels        Destination pixel buffer.
 * @param stride_pixels Stride of the buffer in pixels.
 * @param width         Buffer width in pixels.
 * @param height        Buffer height in pixels.
 * @param x_off         Horizontal offset into the buffer.
 * @param y_off         Vertical offset into the buffer.
 * @param ball          Ball to draw.
 */
static void draw_circle(uint32_t *pixels, int stride_pixels, int width, int height, int x_off, int y_off,
						const Ball *ball)
{
	int cx = (int)(ball->x + 0.5);
	int cy = (int)(ball->y + 0.5);
	uint32_t solid_color = 0xFF000000u | (ball->color & 0x00FFFFFFu);
	uint32_t stride_bytes = (uint32_t)stride_pixels * BYTES_PER_PIXEL;

	for (int i = 0; i < ball->pixel_count; i++) {
		int dx = ball->pixel_offsets[(ptrdiff_t)i * 2];
		int dy = ball->pixel_offsets[(ptrdiff_t)i * 2 + 1];
		int px = cx + dx;
		int py = cy + dy;
		if (px >= 0 && px < width && py >= 0 && py < height) {
			put_pixel(pixels, (uint32_t)(px + x_off), (uint32_t)(py + y_off), stride_bytes, g_fb_tiling, solid_color);
		}
	}
}

/**
 * @brief Update ball position, handle wall/floor bouncing and gravity.
 * @param ball          Ball to update.
 * @param screen_width  Drawing area width in pixels.
 * @param screen_height Drawing area height in pixels.
 */
static void update_ball(Ball *ball, int screen_width, int screen_height)
{
	ball->prev_x = (int)(ball->x + 0.5);
	ball->prev_y = (int)(ball->y + 0.5);

	double rad = ball->angle * M_PI / 180.0;
	double next_x = ball->x + ball->speed * cos(rad);
	double next_y = ball->y + ball->speed * sin(rad);

	int hit_h = (next_x - ball->radius <= 0 || next_x + ball->radius >= screen_width);
	int hit_v = (next_y - ball->radius <= 0 || next_y + ball->radius >= screen_height);

	if (hit_h && hit_v) {
		ball->angle += 180.0;
	} else if (hit_h) {
		ball->angle = 180.0 - ball->angle;
	} else if (hit_v) {
		ball->angle = 360.0 - ball->angle;
	}

	rad = ball->angle * M_PI / 180.0;
	next_x = ball->x + ball->speed * cos(rad);
	next_y = ball->y + ball->speed * sin(rad);

	if (ball->angle < 0.0) {
		ball->angle += 360.0;
	}
	if (ball->angle >= 360.0) {
		ball->angle -= 360.0;
	}

	ball->x = next_x;
	ball->y = next_y;

	if (ball->x - ball->radius < 0) {
		ball->x = ball->radius;
	}
	if (ball->x + ball->radius >= screen_width) {
		ball->x = screen_width - ball->radius - 1;
	}
	if (ball->y - ball->radius < 0) {
		ball->y = ball->radius;
	}
	if (ball->y + ball->radius >= screen_height) {
		ball->y = screen_height - ball->radius - 1;
	}
}

/* =========================================================================
 * Framebuffer allocation — allocate fresh scanout buffers for display mode
 * ========================================================================= */

/* =========================================================================
 * Worker thread
 *
 * Waits for the flip thread to start a new frame (g_frame_id advances),
 * then updates and draws its balls while holding g_frame_mutex.
 * Holding the mutex during draw serialises all workers, matching the
 * flock-based serialisation in the multi-process bouncingballs.c.
 * ========================================================================= */
/**
 * @brief Worker thread: renders bouncing balls each frame.
 * @param arg Pointer to WorkerArgs (thread index, ball count, etc.).
 * @return NULL on thread exit.
 */
static void *worker_thread(void *arg)
{
	WorkerArgs *a = (WorkerArgs *)arg;
	int w = g_draw_w;
	int h = g_draw_h;
	int last_frame = 0; /* tracks the last g_frame_id this worker drew for */

	while (!should_exit()) {
		pthread_mutex_lock(&g_frame_mutex);

		/* Wait until the flip thread has started a new frame */
		while (g_frame_id == last_frame && !should_exit()) {
			pthread_cond_wait(&g_cond_cleared, &g_frame_mutex);
		}

		if (should_exit()) {
			/* Wake the flip thread so it does not block in g_cond_drawn */
			pthread_cond_broadcast(&g_cond_drawn);
			pthread_mutex_unlock(&g_frame_mutex);
			break;
		}

		last_frame = g_frame_id;

		/* Update physics and draw into the cleared back buffer.
		 * The mutex is held here, serialising all worker draw calls. */
		for (int i = 0; i < a->num_balls; i++) {
			update_ball(&a->balls[i], w, h);
		}
		for (int i = 0; i < a->num_balls; i++) {
			draw_circle(g_pixels, g_stride_pixels, w, h, g_draw_x_off, g_draw_y_off, &a->balls[i]);
		}

		g_draw_done++;
		if (g_draw_done == g_n_workers) {
			pthread_cond_signal(&g_cond_drawn);
		}

		pthread_mutex_unlock(&g_frame_mutex);
	}

	return NULL;
}

/* =========================================================================
 * Flip thread
 *
 * The sole owner of PAGE_FLIP and WAIT_PAGE_FLIP.  Each frame:
 *
 *   1. QUERY — snapshot completed_seq before any writes this frame.
 *   2. Clear the back buffer (full background restore).
 *   3. Advance g_frame_id and broadcast to wake all worker threads.
 *   4. Wait (via g_cond_drawn) until every worker has finished drawing.
 *   5. PAGE_FLIP — writes PLANE_SURF; hardware latches at next vblank.
 *   6. WAIT_PAGE_FLIP — blocks until ISR fires; back buffer is safe to reuse.
 *   7. Swap current_back so the next frame clears the correct buffer.
 *
 * Steps 5-7 happen outside g_frame_mutex so the ioctl sleeps do not
 * block the workers from entering their wait for the next frame.
 * ========================================================================= */
/**
 * @brief Flip thread: page-flips and synchronizes frame cadence.
 * @param arg Unused.
 * @return NULL on thread exit.
 */
static void *flip_thread(void *arg)
{
	(void)arg;
	int frame = 0;
	int fps_frames = 0;
	int prism_buf_idx = 0;
	struct timespec fps_start, fps_now;
	clock_gettime(CLOCK_MONOTONIC, &fps_start);

	while (!should_exit()) {
		{
			int key = kbhit();
			if (key) {
				if (key == 'f' || key == 'F')
					g_show_fps = !g_show_fps;
				else
					break;
			}
		}

		/* --- Prism mode: get next available buffer --- */
		if (g_use_prism) {
			int rc = prism_next_buffer(&g_pc, &prism_buf_idx);
			if (rc == 1) {
				usleep(1000);
				continue;
			}
		}

		pthread_mutex_lock(&g_frame_mutex);

		/* Step 1: snapshot completed_seq (display / direct window only) */
		if (!g_use_prism) {
			for (int d = 0; d < g_display_count; d++) {
				struct iegd_page_flip_wait *wb = &g_flip_waits[d];
				*wb = (struct iegd_page_flip_wait){.flags = IEGD_PAGE_FLIP_QUERY, .sequence = 0};
				if (g_displays[d].display_name[0] != '\0') {
					snprintf(wb->display_name, sizeof(wb->display_name), "%s", g_displays[d].display_name);
				}
				if (ioctl(g_fd, IEGD_IOCTL_WAIT_PAGE_FLIP, wb) < 0) {
					ERR("WAIT_PAGE_FLIP query failed on %s: %s\n", g_displays[d].display_name, IEGD_TEST_STRERR(errno));
					request_exit();
					pthread_cond_broadcast(&g_cond_cleared);
					pthread_cond_broadcast(&g_cond_drawn);
					pthread_mutex_unlock(&g_frame_mutex);
					goto flip_thread_exit;
				}
			}
		}

		/* Step 2: set up target buffer and clear */
		if (g_use_prism) {
			/* Prism: render into the shared buffer */
			g_pixels = (uint32_t *)g_pc.bufs_map[prism_buf_idx];
			uint32_t *p = g_pixels;
			size_t fill_count = g_pc.buf_size / sizeof(uint32_t);
			for (size_t i = 0; i < fill_count; i++)
				p[i] = 0xFF000000u;
		} else {
			/* Clear scratch buffer to opaque black */
			size_t fill_count = (size_t)g_draw_w * (size_t)g_draw_h;
			for (size_t i = 0; i < fill_count; i++) {
				g_scratch_pixels[i] = 0xFF000000u;
			}
		}

		/* Step 3: start new frame — wake all workers */
		g_draw_done = 0;
		g_frame_id++;
		pthread_cond_broadcast(&g_cond_cleared);

		/* Step 4: wait for every worker to finish drawing */
		while (g_draw_done < g_n_workers && !should_exit()) {
			struct timespec ts;
			clock_gettime(CLOCK_REALTIME, &ts);
			ts.tv_nsec += 100000000; /* 100 ms */
			if (ts.tv_nsec >= 1000000000) {
				ts.tv_sec++;
				ts.tv_nsec -= 1000000000;
			}
			pthread_cond_timedwait(&g_cond_drawn, &g_frame_mutex, &ts);
		}

		pthread_mutex_unlock(&g_frame_mutex);

		if (should_exit())
			break;

		/* Step 5-6: present the frame */
		if (g_use_prism) {
			if (g_digits.pixels && g_show_fps && g_cur_fps > 0) {
				uint32_t stride_bytes = (uint32_t)g_stride_pixels * BYTES_PER_PIXEL;
				fps_overlay_cpu(g_pixels, stride_bytes, (uint32_t)g_draw_w, (uint32_t)g_draw_h, g_fb_tiling, &g_digits,
								g_cur_fps);
			}
			/* Commit this buffer to Prism */
			if (prism_commit_buffer(&g_pc, prism_buf_idx) < 0)
				break;
		} else {
			/* Display / direct window: copy scratch pixels to all displays and page-flip */
			for (int d = 0; d < g_display_count; d++) {
				struct iegd_display_info *disp = &g_displays[d];
				int back_idx = g_current_back[d];
				uint32_t *dst_map = (uint32_t *)g_fb_maps[d][back_idx];
				uint32_t w = disp->width < (uint32_t)g_draw_w ? disp->width : (uint32_t)g_draw_w;
				uint32_t h = disp->height < (uint32_t)g_draw_h ? disp->height : (uint32_t)g_draw_h;

				memset(dst_map, 0, (size_t)disp->stride * disp->height);

				for (uint32_t y = 0; y < h; y++) {
					for (uint32_t x = 0; x < w; x++) {
						uint32_t color = g_scratch_pixels[(y * g_draw_w) + x];
						put_pixel(dst_map, x, y, disp->stride, disp->tiling, color);
					}
				}

				if (g_digits.pixels && g_show_fps && g_cur_fps > 0) {
					fps_overlay_cpu(dst_map, disp->stride, disp->width, disp->height, disp->tiling, &g_digits,
									g_cur_fps);
				}

				struct iegd_page_flip_wait *wb = &g_flip_waits[d];
				struct iegd_page_flip flip = {.handle = g_gpuvm_handles[d][back_idx], .flags = 0};
				wb->flags = 0;
				snprintf(flip.display_name, sizeof(flip.display_name), "%s", disp->display_name);

				if (ioctl(g_fd, IEGD_IOCTL_PAGE_FLIP, &flip) < 0) {
					ERR("PAGE_FLIP failed on %s: %s\n", disp->display_name, IEGD_TEST_STRERR(errno));
					goto flip_thread_exit;
				}
				if (ioctl(g_fd, IEGD_IOCTL_WAIT_PAGE_FLIP, wb) < 0) {
					ERR("WAIT_PAGE_FLIP failed on %s: %s\n", disp->display_name, IEGD_TEST_STRERR(errno));
					goto flip_thread_exit;
				}

				g_current_back[d] ^= 1;
			}
		}

		frame++;
		fps_frames++;

		clock_gettime(CLOCK_MONOTONIC, &fps_now);
		double elapsed =
			(double)(fps_now.tv_sec - fps_start.tv_sec) + (double)(fps_now.tv_nsec - fps_start.tv_nsec) * 1e-9;
		if (elapsed >= 1.0) {
			g_cur_fps = (uint32_t)((double)fps_frames / elapsed + 0.5);
			fps_frames = 0;
			fps_start = fps_now;
		}
	}

flip_thread_exit:
	/* Signal workers to exit */
	request_exit();
	pthread_mutex_lock(&g_frame_mutex);
	pthread_cond_broadcast(&g_cond_cleared);
	pthread_mutex_unlock(&g_frame_mutex);

	return NULL;
}

/**
 * @brief Entry point for the multi-threaded bouncing-ball demo.
 * @param argc Argument count.
 * @param argv Argument vector (see --help for usage).
 * @return 0 on success, 1 on error.
 */
int main(int argc, char *argv[])
{
	int ret = 0;
	int n_instances = DEFAULT_INSTANCES;
	int balls_per_thread = DEFAULT_BALLS;
	int use_same_color = 0;
	uint32_t shared_color = 0;
	int window = 0;
	int use_prism = 0;
	int win_x = DEFAULT_WIN_X, win_y = DEFAULT_WIN_Y;
	int win_w = DEFAULT_WIN_W, win_h = DEFAULT_WIN_H;

	/* --- Parse arguments ------------------------------------------------ */
	char target_display[IEGD_DISPLAY_NAME_LEN] = {0};

	int pos_args[7];
	int npos = 0;
	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], "-d") == 0 && i + 1 < argc) {
			snprintf(target_display, sizeof(target_display), "%s", argv[++i]);
		} else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
			printf("Usage: %s [-h|--help] [-d display] [N] [BALLS] [SAME] [X Y W H]\n\n", argv[0]);
			printf("Multi-threaded CPU-rendered bouncing balls demo.\n\n");
			printf("If the Prism compositor is running, renders in a window;\n");
			printf("otherwise falls back to full-screen display mode.\n\n");
			printf("Options:\n");
			printf("  -h, --help  Show this help message and exit\n");
			printf("  -d display  Target display name (e.g. HDMI-0, DP-1)\n\n");
			printf("Arguments:\n");
			printf("  N       Worker threads (default %d, max %d)\n", DEFAULT_INSTANCES, MAX_INSTANCES);
			printf("  BALLS   Balls per thread (default %d, max %d)\n", DEFAULT_BALLS, MAX_BALLS);
			printf("  SAME    1 = all threads share one colour, 0 = per-thread random (default 0)\n");
			printf("  X Y W H Window position and size (default %d %d %d %d)\n", DEFAULT_WIN_X, DEFAULT_WIN_Y,
				   DEFAULT_WIN_W, DEFAULT_WIN_H);
			printf("\nExamples:\n");
			printf("  %s                          # display mode\n", argv[0]);
			printf("  %s -d HDMI-0                # display mode on HDMI-0\n", argv[0]);
			printf("  %s 14 100 1                 # 14 threads, 100 balls, same color\n", argv[0]);
			printf("  %s 5 50 0 200 200 800 600   # Prism window at (200,200)\n", argv[0]);
			return 0;
		} else if (npos < 7) {
			pos_args[npos++] = (int)strtol(argv[i], NULL, 10);
		}
	}
	if (npos > 0) {
		n_instances = pos_args[0];
	}
	if (npos > 1) {
		balls_per_thread = pos_args[1];
	}
	if (npos > 2) {
		use_same_color = pos_args[2];
	}
	if (npos > 6) {
		window = 1;
		win_x = pos_args[3];
		win_y = pos_args[4];
		win_w = pos_args[5];
		win_h = pos_args[6];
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

	if (n_instances < 1 || n_instances > MAX_INSTANCES) {
		ERR("NUM_INSTANCES must be 1..%d\n", MAX_INSTANCES);
		return 1;
	}
	if (balls_per_thread < 1 || balls_per_thread > MAX_BALLS) {
		ERR("BALLS_PER_INSTANCE must be 1..%d\n", MAX_BALLS);
		return 1;
	}

	INFO("Multi-Thread Bouncing Balls\n");
	INFO("===========================\n");
	INFO("Worker threads:     %d\n", n_instances);
	INFO("Balls per thread:   %d\n", balls_per_thread);
	INFO("Total balls:        %d\n", n_instances * balls_per_thread);
	INFO("Same-color mode:    %s\n", use_same_color ? "YES" : "NO");
	if (window) {
		INFO("Window geometry:    %dx%d at (%d,%d) (requires Prism)\n", win_w, win_h, win_x, win_y);
	} else {
		INFO("Display mode:       full-screen\n");
	}
	INFO("Press 'f' to toggle FPS, any other key or Ctrl-C to exit\n\n");

	signal(SIGTERM, signal_handler);
	signal(SIGINT, signal_handler);

	/* Seed PRNG state via a local variable to avoid racing with threads that
	 * read g_rand_state under g_rand_mutex; assign once under the mutex. */
	{
		unsigned int seed = 0;
		size_t filled = 0;

		while (filled < sizeof(seed)) {
			ssize_t ret = getrandom((char *)&seed + filled, sizeof(seed) - filled, 0);

			if (ret > 0) {
				filled += (size_t)ret;
				continue;
			}
			if (ret < 0 && errno == EINTR) {
				continue;
			}
			{
				struct timespec ts_seed;

				if (clock_gettime(CLOCK_MONOTONIC, &ts_seed) == 0) {
					seed = (unsigned int)(ts_seed.tv_sec ^ ts_seed.tv_nsec);
				} else {
					uint64_t ts = (uint64_t)time(NULL);

					seed = (unsigned int)(ts ^ (ts >> 32));
				}
			}
			break;
		}
		pthread_mutex_lock(&g_rand_mutex);
		g_rand_state = seed;
		pthread_mutex_unlock(&g_rand_mutex);
	}

	if (use_same_color) {
		uint8_t rgb[3];
		size_t rgb_filled = 0;

		while (rgb_filled < sizeof(rgb)) {
			ssize_t ret = getrandom((char *)rgb + rgb_filled, sizeof(rgb) - rgb_filled, 0);
			if (ret > 0) {
				rgb_filled += (size_t)ret;
				continue;
			}
			if (ret < 0 && errno == EINTR) {
				continue;
			}
			pthread_mutex_lock(&g_rand_mutex);
			for (size_t i = rgb_filled; i < sizeof(rgb); i++) {
				rgb[i] = (uint8_t)(rand_r(&g_rand_state) % 256);
			}
			pthread_mutex_unlock(&g_rand_mutex);
			rgb_filled = sizeof(rgb);
			break;
		}
		shared_color = 0x80000000u | ((uint32_t)rgb[0] << 16) | ((uint32_t)rgb[1] << 8) | rgb[2];
		INFO("Shared color: 0x%08x\n\n", shared_color);
	}

	/* --- Open device ---------------------------------------------------- */
	g_fd = open("/dev/iegd", O_RDWR);
	if (g_fd < 0) {
		ERR("Failed to open /dev/iegd: %s\n", IEGD_TEST_STRERR(errno));
		return 1;
	}

	/* Gen12/TGL has no Tile-64; request the platform default shared-buffer
	 * tiling (Tile-Y on TGL, Tile-4 on Xe2) so Prism composites them. */
	uint32_t prism_req_tiling = iegd_caps_default_tiling(iegd_caps_from_fd(g_fd));

	/* --- Get display info ------------------------------------------------ */
	if (target_display[0] != '\0') {
		struct iegd_display_info found[MAX_OUTPUT_DISPLAYS] = {{0}};

		g_display_count = discover_all_displays(g_fd, found, MAX_OUTPUT_DISPLAYS);
		if (g_display_count < 0) {
			ERR("GET_DISPLAY_LIST failed: %s\n", IEGD_TEST_STRERR(errno));
			close(g_fd);
			return 1;
		}
		for (int i = 0; i < g_display_count; i++) {
			if (strcmp(found[i].display_name, target_display) == 0) {
				g_displays[0] = found[i];
				g_display_count = 1;
				break;
			}
		}
		if (g_display_count != 1 || strcmp(g_displays[0].display_name, target_display) != 0) {
			ERR("Display %s not found\n", target_display);
			close(g_fd);
			return 1;
		}
	} else {
		struct iegd_display_info found[MAX_OUTPUT_DISPLAYS] = {{0}};
		g_display_count = discover_all_displays(g_fd, found, MAX_OUTPUT_DISPLAYS);
		if (g_display_count < 0) {
			ERR("GET_DISPLAY_LIST failed: %s\n", IEGD_TEST_STRERR(errno));
			close(g_fd);
			return 1;
		}
		for (int i = 0; i < g_display_count; i++) {
			g_displays[i] = found[i];
		}
	}

	if (g_display_count == 0) {
		ERR("No enabled displays found\n");
		close(g_fd);
		return 1;
	}

	/* --- Try Prism compositor — if available, use window mode ----------- */
	prism_client_init(&g_pc);
	if (prism_connect(g_fd, &g_pc, "bb", win_x, win_y, win_w, win_h, prism_req_tiling, 0, target_display) == 0) {
		use_prism = 1;
		window = 1;
		INFO("\u2713 Prism connected (id=%u, triple-buffered)\n", g_pc.id);
	} else {
		INFO("  Prism not running, using display mode\n");
	}

	/* --- Load FPS digits sprite ----------------------------------------- */
	{
		char exe_path[PATH_MAX];
		ssize_t len = readlink("/proc/self/exe", exe_path, sizeof(exe_path) - 1);

		if (len > 0) {
			char dig_path[PATH_MAX];

			exe_path[len] = '\0';
			if (iegd_test_join_path_bounded(dig_path, sizeof(dig_path), dirname(exe_path),
											"digits16x16") < 0) { // NOLINT(concurrency-mt-unsafe)
				dig_path[0] = '\0';
			}
			int w = 0, h = 0, ch = 0;
			unsigned char *data = stbi_load(dig_path, &w, &h, &ch, 4);
			if (data) {
				g_digits.width = w;
				g_digits.height = h;
				g_digits.pixels = malloc((size_t)w * (size_t)h * sizeof(uint32_t));
				if (g_digits.pixels) {
					for (int i = 0; i < w * h; i++) {
						uint8_t r = data[i * 4 + 0];
						uint8_t g = data[i * 4 + 1];
						uint8_t b = data[i * 4 + 2];
						uint8_t a = data[i * 4 + 3];
						g_digits.pixels[i] =
							((uint32_t)a << 24) | ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
					}
					INFO("FPS digits: %s %dx%d\n", dig_path, w, h);
				}
				stbi_image_free(data);
			} else {
				INFO("No FPS digits at %s (overlay disabled)\n", dig_path);
			}
		}
	}

	/* --- Set drawing dimensions ----------------------------------------- */
	g_use_prism = use_prism;
	g_win_w = win_w;
	g_win_h = win_h;

	if (use_prism) {
		g_draw_w = win_w;
		g_draw_h = win_h;
		g_draw_x_off = 0;
		g_draw_y_off = 0;
	} else {
		int max_w = 0, max_h = 0;
		for (int d = 0; d < g_display_count; d++) {
			INFO("Output display: %s (index %u)%s\n", g_displays[d].display_name, g_displays[d].display_index,
				 target_display[0] != '\0' ? "" : " [default/all enabled]");
			INFO("  FB: %ux%u stride=%u size=%u bytes\n", g_displays[d].width, g_displays[d].height,
				 g_displays[d].stride, g_displays[d].stride * g_displays[d].height);
			if ((int)g_displays[d].width > max_w) {
				max_w = (int)g_displays[d].width;
			}
			if ((int)g_displays[d].height > max_h) {
				max_h = (int)g_displays[d].height;
			}
		}
		g_draw_w = max_w;
		g_draw_h = max_h;
		g_draw_x_off = 0;
		g_draw_y_off = 0;

		if (g_draw_w <= 0 || g_draw_h <= 0) {
			ERR("Invalid display dimensions\n");
			close(g_fd);
			return 1;
		}
		g_scratch_pixels = malloc((size_t)g_draw_w * (size_t)g_draw_h * sizeof(uint32_t));
		if (!g_scratch_pixels) {
			ERR("malloc g_scratch_pixels failed\n");
			close(g_fd);
			return 1;
		}
		g_pixels = g_scratch_pixels;
		g_stride_pixels = g_draw_w;
		g_fb_tiling = IEGD_TILING_LINEAR;
	}

	if (use_prism) {
		g_stride_pixels = (int)(g_pc.buf_stride / BYTES_PER_PIXEL);
		g_fb_tiling = g_pc.buf_tiling;
		/* Prism owns the display — skip framebuffer allocation */
	}

	/* --- Allocate framebuffers ------------------------------------------- */
	if (!use_prism) {
		for (int d = 0; d < g_display_count; d++) {
			size_t fb_size = (size_t)g_displays[d].stride * g_displays[d].height;

			for (int i = 0; i < 2; i++) {
				struct iegd_alloc_gpuvm alloc_gpuvm = {
					.flags = IEGD_ALLOC_SCANOUT,
					.size = fb_size,
					.vma_alignment = 1,
				};
				snprintf(alloc_gpuvm.display_name, sizeof(alloc_gpuvm.display_name), "%s", g_displays[d].display_name);

				if (ioctl(g_fd, IEGD_IOCTL_ALLOC_GPUVM, &alloc_gpuvm) < 0) {
					int saved_errno = errno;

					if (saved_errno == EACCES) {
						ERR("ALLOC_GPUVM[%d] denied for %s: not the display owner\n", i, g_displays[d].display_name);
						release_scanout_buffers();
						free(g_scratch_pixels);
						close(g_fd);
						return 0;
					}
					ERR("ALLOC_GPUVM[%d] failed for %s: %s\n", i, g_displays[d].display_name,
						IEGD_TEST_STRERR(saved_errno));
					release_scanout_buffers();
					free(g_scratch_pixels);
					close(g_fd);
					return 1;
				}
				g_gpuvm_handles[d][i] = alloc_gpuvm.handle;

				void *map = mmap(NULL, fb_size, PROT_READ | PROT_WRITE, MAP_SHARED, g_fd, (off_t)alloc_gpuvm.handle);
				if (map == MAP_FAILED) {
					ERR("mmap[%d] failed for %s\n", i, g_displays[d].display_name);
					release_scanout_buffers();
					free(g_scratch_pixels);
					close(g_fd);
					return 1;
				}
				g_fb_maps[d][i] = map;
			}
			g_current_back[d] = 0;
			g_original_fbs[d] = malloc(fb_size);
			if (!g_original_fbs[d]) {
				ERR("malloc original_fb failed for %s\n", g_displays[d].display_name);
				release_scanout_buffers();
				free(g_scratch_pixels);
				close(g_fd);
				return 1;
			}
			memcpy(g_original_fbs[d], g_fb_maps[d][1], fb_size);
			for (size_t pixel = 0; pixel < fb_size / sizeof(uint32_t); pixel++) {
				g_original_fbs[d][pixel] = 0xFF000000u;
			}
		}
		INFO("\u2713 Allocated double-buffered scanout GPUVMs for %d display(s)\n\n", g_display_count);
	}

	/* --- Allocate and initialise balls for all workers ------------------ */
	WorkerArgs *wargs = calloc(n_instances, sizeof(WorkerArgs));
	if (!wargs) {
		ERR("calloc WorkerArgs failed\n");
		if (use_prism) {
			prism_disconnect(g_fd, &g_pc);
		} else {
			release_scanout_buffers();
			free(g_scratch_pixels);
		}
		close(g_fd);
		return 1;
	}

	for (int t = 0; t < n_instances; t++) {
		wargs[t].thread_id = t;
		wargs[t].num_balls = balls_per_thread;
		wargs[t].use_same_color = use_same_color;
		wargs[t].shared_color = shared_color;
		wargs[t].balls = malloc(balls_per_thread * sizeof(Ball));
		if (!wargs[t].balls) {
			ERR("malloc balls[%d] failed\n", t);
			for (int i = 0; i < t; i++) {
				for (int b = 0; b < balls_per_thread; b++) {
					free(wargs[i].balls[b].pixel_offsets);
				}
				free(wargs[i].balls);
			}
			free(wargs);
			if (use_prism) {
				prism_disconnect(g_fd, &g_pc);
			} else {
				release_scanout_buffers();
				free(g_scratch_pixels);
			}
			close(g_fd);
			return 1;
		}
		INFO("Thread %d: generating %d ball%s\n", t, balls_per_thread, balls_per_thread > 1 ? "s" : "");
		for (int b = 0; b < balls_per_thread; b++) {
			wargs[t].balls[b] = generate_ball(g_draw_w, g_draw_h, use_same_color, shared_color);
			precompute_ball_pixels(&wargs[t].balls[b]);
		}
	}
	INFO("\n");

	/* --- Terminal mode -------------------------------------------------- */
	struct termios old_tio;
	set_noncanonical_mode(&old_tio);

	/* --- Launch threads ------------------------------------------------- */
	g_n_workers = n_instances;

	pthread_t *wtids = malloc(n_instances * sizeof(pthread_t));
	if (!wtids) {
		ERR("malloc wtids failed\n");
		restore_terminal_mode(&old_tio);
		for (int t = 0; t < n_instances; t++) {
			if (wargs[t].balls) {
				for (int b = 0; b < balls_per_thread; b++) {
					free(wargs[t].balls[b].pixel_offsets);
				}
			}
			free(wargs[t].balls);
		}
		free(wargs);
		if (use_prism) {
			prism_disconnect(g_fd, &g_pc);
		} else {
			release_scanout_buffers();
			free(g_scratch_pixels);
		}
		close(g_fd);
		return 1;
	}

	pthread_t ftid = 0;
	int started_workers = 0;
	int flip_started = 0;
	int create_ret = 0;
	for (int t = 0; t < n_instances; t++) {
		create_ret = pthread_create(&wtids[t], NULL, worker_thread, &wargs[t]);
		if (create_ret != 0) {
			ERR("pthread_create worker %d failed: %s\n", t, IEGD_TEST_STRERR(create_ret));
			ret = 1;
			request_exit();
			pthread_mutex_lock(&g_frame_mutex);
			g_n_workers = started_workers; /* update before broadcast so workers see correct count */
			pthread_cond_broadcast(&g_cond_cleared);
			pthread_mutex_unlock(&g_frame_mutex);
			for (int j = 0; j < started_workers; j++) {
				pthread_join(wtids[j], NULL);
			}
			restore_terminal_mode(&old_tio);
			goto cleanup;
		}
		started_workers++;
	}
	create_ret = pthread_create(&ftid, NULL, flip_thread, NULL);
	if (create_ret != 0) {
		ERR("pthread_create flip thread failed: %s\n", IEGD_TEST_STRERR(create_ret));
		ret = 1;
		request_exit();
		pthread_mutex_lock(&g_frame_mutex);
		pthread_cond_broadcast(&g_cond_cleared);
		pthread_mutex_unlock(&g_frame_mutex);
		for (int t = 0; t < started_workers; t++) {
			pthread_join(wtids[t], NULL);
		}
		restore_terminal_mode(&old_tio);
		goto cleanup;
	}
	flip_started = 1;

	INFO("All threads launched.  Running...\n");

	/* --- Wait for flip thread (exits on kbhit or signal) --------------- */
	if (flip_started) {
		pthread_join(ftid, NULL);
	}

	/* --- Signal and join workers ---------------------------------------- */
	request_exit();
	pthread_mutex_lock(&g_frame_mutex);
	pthread_cond_broadcast(&g_cond_cleared);
	pthread_mutex_unlock(&g_frame_mutex);
	for (int t = 0; t < started_workers; t++) {
		pthread_join(wtids[t], NULL);
	}

	restore_terminal_mode(&old_tio);
	INFO("\n\u2713 All threads stopped\n");

	if (!use_prism) {
		restore_scanout_buffers();
		INFO("✓ Display restored\n");
	}

cleanup:
	/* --- Free resources ------------------------------------------------- */
	free(wtids);
	for (int t = 0; t < n_instances; t++) {
		if (wargs[t].balls) {
			for (int b = 0; b < balls_per_thread; b++) {
				free(wargs[t].balls[b].pixel_offsets);
			}
		}
		free(wargs[t].balls);
	}
	free(wargs);

	if (use_prism) {
		prism_disconnect(g_fd, &g_pc);
	} else {
		release_scanout_buffers();
		free(g_scratch_pixels);
	}

	close(g_fd);
	if (!ret)
		INFO("✓ Done\n");
	return ret;
}
