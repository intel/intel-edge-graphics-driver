/* SPDX-License-Identifier: MIT */

/*
 * Copyright © 2025 Intel Corporation
 *
 * IEGD Telemetry Test Suite
 * Comprehensive validation of all telemetry features
 */

#include <stdio.h>
#include <stdlib.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <errno.h>
#include <string.h>
#include <time.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdatomic.h>
#include <pthread.h>
#include <sys/mman.h>
#include <iegd_ioctl.h>
#include "build_render_bb.h" /* header-only render batch builder (render load) */
#include "iegd_platform_helper.h"

/* Test result markers */
#define PASS "\033[32m✓\033[0m"
#define FAIL "\033[31m✗\033[0m"
#define WARN "\033[33m⚠\033[0m"
#define INFO "\033[36mℹ\033[0m"

/* Test statistics */
static struct
{
	int total;
	int passed;
	int failed;
	int warnings;
} test_stats = {0, 0, 0, 0};

/* Test context */
static int device_fd = -1;

/*
 * Thread-safe replacements for the mt-unsafe sleep()/usleep()/strerror().
 * err_str() formats into a thread-local buffer so concurrent callers never
 * share storage; sleep_s()/sleep_ms() wrap nanosleep().
 */
static const char *err_str(int errnum)
{
	static __thread char buf[128];

	/*
	 * strerror_r() has two incompatible ABIs:
	 *   GNU  (_GNU_SOURCE): returns char *, which may point into buf or to a
	 *                        static string; the result is copied into buf.
	 *   POSIX (XSI):        returns int (0 on success)
	 * Select the right calling convention at compile time.
	 */
#if defined(_GNU_SOURCE)
	const char *s = strerror_r(errnum, buf, sizeof(buf));

	if (s != buf) {
		snprintf(buf, sizeof(buf), "%s", s);
	}
#else
	if (strerror_r(errnum, buf, sizeof(buf)) != 0) {
		snprintf(buf, sizeof(buf), "errno %d", errnum);
	}
#endif
	return buf;
}

static void sleep_s(unsigned int seconds)
{
	struct timespec ts = {.tv_sec = seconds, .tv_nsec = 0};

	nanosleep(&ts, NULL);
}

static void sleep_ms(unsigned int ms)
{
	struct timespec ts = {.tv_sec = ms / 1000, .tv_nsec = (long)(ms % 1000) * 1000000L};

	nanosleep(&ts, NULL);
}

/*
 * Helper: Read RAPL power from sysfs
 */
static double read_rapl_power(void)
{
	static int rapl_fd = -1;
	static uint64_t energy_prev = 0;
	static uint64_t time_prev = 0;
	static uint64_t energy_max = 0; /* wrap range from max_energy_range_uj */

	if (rapl_fd == -1) {
		const char *paths[] = {
			"/sys/class/powercap/intel-rapl-mmio/intel-rapl-mmio:0/energy_uj",
			"/sys/class/powercap/intel-rapl/intel-rapl:0/energy_uj",
		};
		const char *range_paths[] = {
			"/sys/class/powercap/intel-rapl-mmio/intel-rapl-mmio:0/max_energy_range_uj",
			"/sys/class/powercap/intel-rapl/intel-rapl:0/max_energy_range_uj",
		};
		size_t picked = 0;
		for (size_t i = 0; i < sizeof(paths) / sizeof(paths[0]); i++) {
			rapl_fd = open(paths[i], O_RDONLY);
			if (rapl_fd >= 0) {
				picked = i;
				break;
			}
		}
		if (rapl_fd < 0) {
			return -1.0;
		}

		/* Counter wrap range, used to correct a wrapped delta below. */
		int range_fd = open(range_paths[picked], O_RDONLY);
		if (range_fd >= 0) {
			char rbuf[64];
			ssize_t rn = read(range_fd, rbuf, sizeof(rbuf) - 1);
			if (rn > 0) {
				rbuf[rn] = '\0';
				energy_max = strtoull(rbuf, NULL, 10);
			}
			close(range_fd);
		}

		char buf[64];
		ssize_t n = read(rapl_fd, buf, sizeof(buf) - 1);
		if (n <= 0) {
			close(rapl_fd);
			rapl_fd = -1;
			return -1.0;
		}
		buf[n] = '\0';
		energy_prev = strtoull(buf, NULL, 10);
		struct timespec ts;
		clock_gettime(CLOCK_MONOTONIC, &ts);
		time_prev = ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
		return 0.0;
	}

	lseek(rapl_fd, 0, SEEK_SET);
	char buf[64];
	ssize_t n = read(rapl_fd, buf, sizeof(buf) - 1);
	if (n <= 0) {
		return -1.0;
	}
	buf[n] = '\0';

	uint64_t energy_cur = strtoull(buf, NULL, 10);
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	uint64_t time_cur = ts.tv_sec * 1000 + ts.tv_nsec / 1000000;

	/* Correct a wrapped energy counter using the domain's max range. */
	uint64_t delta_energy = 0;
	if (energy_cur >= energy_prev) {
		delta_energy = energy_cur - energy_prev;
	} else if (energy_max) {
		delta_energy = energy_max - energy_prev + energy_cur;
	} else {
		/* Wrap with unknown range: re-baseline and skip this sample. */
		energy_prev = energy_cur;
		time_prev = time_cur;
		return -1.0;
	}
	uint64_t delta_time = time_cur - time_prev;

	energy_prev = energy_cur;
	time_prev = time_cur;

	if (delta_time > 0) {
		return (double)delta_energy / (double)delta_time / 1000.0;
	}

	return 0.0;
}

/*
 * Helper: Decode throttle reasons bitmask
 */
static const char *decode_throttle(uint32_t reasons)
{
	static char buf[128];
	int pos = 0;

	if (reasons == 0) {
		return "NONE";
	}

	buf[0] = '\0';
	if (reasons & (1u << 0)) {
		pos += snprintf(buf + pos, sizeof(buf) - pos, "PROCHOT");
	}
	if (reasons & (1u << 1)) {
		pos += snprintf(buf + pos, sizeof(buf) - pos, "%sTHERMAL", pos ? "," : "");
	}
	if (reasons & (1u << 5)) {
		pos += snprintf(buf + pos, sizeof(buf) - pos, "%sRATL", pos ? "," : "");
	}
	if (reasons & (1u << 6)) {
		pos += snprintf(buf + pos, sizeof(buf) - pos, "%sVR_THERM", pos ? "," : "");
	}
	if (reasons & (1u << 7)) {
		pos += snprintf(buf + pos, sizeof(buf) - pos, "%sVR_TDC", pos ? "," : "");
	}
	if (reasons & (1u << 8)) {
		pos += snprintf(buf + pos, sizeof(buf) - pos, "%sPL4", pos ? "," : "");
	}
	if (reasons & (1u << 10)) {
		pos += snprintf(buf + pos, sizeof(buf) - pos, "%sPL1", pos ? "," : "");
	}
	if (reasons & (1u << 11)) {
		pos += snprintf(buf + pos, sizeof(buf) - pos, "%sPL2", pos ? "," : "");
	}
	if (reasons & (1u << 13)) {
		pos += snprintf(buf + pos, sizeof(buf) - pos, "%sINEFFICIENT", pos ? "," : "");
	}

	/* Only unhandled bits were set; report the raw mask. */
	if (pos == 0) {
		snprintf(buf, sizeof(buf), "0x%08x", reasons);
	}

	return buf;
}

/*
 * Helper: Read package temperature from sysfs
 */
static int read_package_temp(void)
{
	FILE *fp = NULL;
	char path[256], type[64];

	for (int i = 0; i < 10; i++) {
		snprintf(path, sizeof(path), "/sys/class/thermal/thermal_zone%d/type", i);
		fp = fopen(path, "r");
		if (!fp) {
			continue;
		}

		if (fgets(type, sizeof(type), fp)) {
			type[strcspn(type, "\n")] = 0;
			if (strcmp(type, "x86_pkg_temp") == 0) {
				fclose(fp);
				snprintf(path, sizeof(path), "/sys/class/thermal/thermal_zone%d/temp", i);
				fp = fopen(path, "r");
				if (fp) {
					char tbuf[32];
					if (fgets(tbuf, sizeof(tbuf), fp)) {
						fclose(fp);
						return (int)(strtol(tbuf, NULL, 10) / 1000);
					}
					fclose(fp);
				}
				return -1;
			}
		}
		fclose(fp);
	}
	return -1;
}

/*
 * GPU load generator
 *
 * A self-contained workload run on a background thread so a test can sample
 * telemetry while the GT is busy.  Two engines are supported: the blitter
 * (XY_FAST_COPY_BLT, modelled on iegd_bb_blit.c) and the render engine (a 3D
 * copy built by the header-only render batch builder).  The thread loops
 * submitting batches until asked to stop, keeping the GT out of RC6 / at C0
 * and driving the corresponding engine's utilization counter.
 */
#define XY_FAST_COPY_BLT ((2 << 29) | (0x42 << 22) | 0x8)
#define XY_FAST_COPY_SRC_TILING_Yf (1 << 31)
#define XY_FAST_COPY_DST_TILING_Yf (1 << 30)
#define XY_FAST_COPY_COLOR_DEPTH_32 (3 << 24)

#define LOAD_WIDTH 256
#define LOAD_HEIGHT 256
#define LOAD_STRIDE (LOAD_WIDTH * 4)
#define LOAD_SIZE (LOAD_HEIGHT * LOAD_STRIDE)
#define LOAD_RENDER_BB_SIZE (32 * 1024) /* command + state area for a render batch */

enum load_engine
{
	LOAD_ENGINE_BLITTER,
	LOAD_ENGINE_RENDER,
};

/* Load-generator thread state (one generator active at a time). */
static atomic_int load_running;
static pthread_t load_thread_id;
static int load_active;
static struct
{
	int fd;
	enum load_engine engine;
} load_ctx;

struct load_gpuvm
{
	uint32_t handle;
	uint32_t size;
	uint64_t gpu_addr;
};

static int load_new_gpuvm(int fd, uint32_t size, uint32_t flags, struct load_gpuvm *gpuvm)
{
	struct iegd_alloc_gpuvm alloc = {.size = size, .vma_alignment = 4096, .flags = flags};

	if (ioctl(fd, IEGD_IOCTL_ALLOC_GPUVM, &alloc) < 0) {
		return -1;
	}

	gpuvm->handle = alloc.handle;
	gpuvm->gpu_addr = alloc.gpu_addr;
	gpuvm->size = size;
	return 0;
}

static void load_free_gpuvm(int fd, struct load_gpuvm *gpuvm)
{
	struct iegd_close_gpuvm destroy = {.handle = gpuvm->handle};

	ioctl(fd, IEGD_IOCTL_CLOSE_GPUVM, &destroy);
}

/*
 * load_emit_blit - Write an XY_FAST_COPY_BLT batch into the batch buffer.
 */
static int load_emit_blit(int fd, struct load_gpuvm *bb, struct load_gpuvm *src, struct load_gpuvm *dst)
{
	uint32_t *ptr = mmap(NULL, bb->size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)bb->handle);

	if (ptr == MAP_FAILED) {
		return -1;
	}

	uint32_t tiling = iegd_tiling_to_tilemode(iegd_caps_default_tiling(iegd_caps_from_fd(fd)));
	struct render_surface src_surf = {.width = LOAD_WIDTH,
									  .height = LOAD_HEIGHT,
									  .stride = LOAD_STRIDE,
									  .format = SURFACEFORMAT_B8G8R8A8_UNORM,
									  .tiling = tiling,
									  .mocs_index = 2,
									  .gpu_addr = src->gpu_addr};
	struct render_surface dst_surf = src_surf;
	struct render_rect rect = {.x = 0, .y = 0, .w = LOAD_WIDTH, .h = LOAD_HEIGHT};
	struct copy_ctx ctx;
	int rc = -1;

	dst_surf.gpu_addr = dst->gpu_addr;
	if (build_copy_start(&ctx, ptr, bb->gpu_addr, bb->size) == 0 &&
		build_copy(&ctx, &(struct copy_op){.src = &src_surf, .src_rect = &rect, .dst = &dst_surf, .dst_rect = &rect}) ==
			0 &&
		build_copy_end(&ctx) == 0) {
		rc = 0;
	}

	munmap(ptr, bb->size);
	return rc;
}

/*
 * load_emit_render - Build a 3D render copy batch (linear surfaces) into bb.
 */
static int load_emit_render(int fd, struct load_gpuvm *bb, struct load_gpuvm *src, struct load_gpuvm *dst)
{
	struct render_surface src_surf = {.width = LOAD_WIDTH,
									  .height = LOAD_HEIGHT,
									  .stride = LOAD_STRIDE,
									  .format = SURFACEFORMAT_B8G8R8A8_UNORM,
									  .tiling = TILEMODE_LINEAR,
									  .mocs_index = 0,
									  .gpu_addr = src->gpu_addr,
									  .cached = 1};
	struct render_surface dst_surf = src_surf;
	struct render_rect rect = {.x = 0, .y = 0, .w = LOAD_WIDTH, .h = LOAD_HEIGHT};
	uint32_t *ptr = mmap(NULL, bb->size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)bb->handle);

	if (ptr == MAP_FAILED) {
		return -1;
	}

	dst_surf.gpu_addr = dst->gpu_addr;

	/* RCS 1:1 copy via build_blit, which honors the Gen12/Xe2 ISA toggle
	 * (bb_set_gen12); build_blit_start() zeroes the batch. */
	struct blit_ctx bctx;
	int rc = (build_blit_start(&bctx, ptr, bb->gpu_addr, bb->size, &dst_surf) < 0 ||
			  build_blit(&bctx, &(struct blit_op){.src = &src_surf,
												  .src_rect = &rect,
												  .dst_rect = &rect,
												  .mode = RENDER_MODE_COPY,
												  .alpha = 1.0f}) < 0 ||
			  build_blit_end(&bctx) < 0)
				 ? -1
				 : 0;

	munmap(ptr, bb->size);
	return rc;
}

/*
 * gpu_load_thread - Submit batches back-to-back until load_running clears.
 *
 * Returns NULL on any setup failure (the test then reports the GPU stayed
 * idle), so the load path never aborts the whole suite.
 */
static void *gpu_load_thread(void *arg)
{
	int fd = load_ctx.fd;
	enum load_engine engine = load_ctx.engine;
	struct load_gpuvm src, dst, bb;
	bool have_src = false, have_dst = false, have_bb = false;
	uint32_t handles[3];
	uint32_t eq_id = 0;
	struct iegd_exec_queue_destroy destroy = {0};

	(void)arg;

	/* Render surfaces must be GPU-bound; the blitter path needs no bind. */
	uint32_t surf_flags = (engine == LOAD_ENGINE_RENDER) ? IEGD_ALLOC_BIND : 0;
	uint32_t bb_size = (engine == LOAD_ENGINE_RENDER) ? LOAD_RENDER_BB_SIZE : 4096;
	uint32_t engine_class = (engine == LOAD_ENGINE_RENDER) ? IEGD_ENGINE_CLASS_RENDER : IEGD_ENGINE_CLASS_BLITTER;

	struct iegd_exec_queue_create create = {.engine_class = engine_class, .num_batchbuffers = 1};

	if (ioctl(fd, IEGD_IOCTL_EXEC_QUEUE_CREATE, &create) < 0) {
		return NULL;
	}
	eq_id = create.exec_queue_id;

	/*
	 * Allocate every object individually and track it, so the single cleanup
	 * path below frees exactly what was created if a later step fails and
	 * always destroys the exec queue.
	 */
	if (load_new_gpuvm(fd, LOAD_SIZE, surf_flags, &src) < 0) {
		goto out;
	}
	have_src = true;
	if (load_new_gpuvm(fd, LOAD_SIZE, surf_flags, &dst) < 0) {
		goto out;
	}
	have_dst = true;
	if (load_new_gpuvm(fd, bb_size, 0, &bb) < 0) {
		goto out;
	}
	have_bb = true;

	if (((engine == LOAD_ENGINE_RENDER) ? load_emit_render(fd, &bb, &src, &dst) : load_emit_blit(fd, &bb, &src, &dst)) <
		0) {
		goto out;
	}

	handles[0] = src.handle;
	handles[1] = dst.handle;
	handles[2] = bb.handle;

	while (atomic_load(&load_running)) {
		struct iegd_exec_batchbuffer exec = {
			.batch_handles = (uintptr_t)&bb.handle,
			.num_batchbuffers = 1,
			.exec_queue_id = eq_id,
			.gpuvm_handles = (uintptr_t)handles,
			.gpuvm_handle_count = 3,
		};
		struct iegd_wait_seqno wait = {0};

		if (ioctl(fd, IEGD_IOCTL_EXEC_BATCHBUFFER, &exec) < 0) {
			break;
		}

		wait.exec_queue_id = eq_id;
		wait.seqno = exec.seqno;
		wait.timeout_ns = 5LL * 1000000000LL;
		if (ioctl(fd, IEGD_IOCTL_WAIT_SEQNO, &wait) < 0) {
			break;
		}
	}

out:
	if (have_src) {
		load_free_gpuvm(fd, &src);
	}
	if (have_dst) {
		load_free_gpuvm(fd, &dst);
	}
	if (have_bb) {
		load_free_gpuvm(fd, &bb);
	}

	destroy.exec_queue_id = eq_id;
	ioctl(fd, IEGD_IOCTL_EXEC_QUEUE_DESTROY, &destroy);
	return NULL;
}

/*
 * gpu_load_start - Spin up the background load generator on @engine.
 * gpu_load_stop  - Signal it to stop and reap the thread.
 *
 * A test brackets a sampled busy interval with these two calls.
 */
static int gpu_load_start(int fd, enum load_engine engine)
{
	load_ctx.fd = fd;
	load_ctx.engine = engine;
	/* Gen12/TGL uses a different render-batch ISA than Xe2; select it so the
	 * build_blit render load targets the right encoding. */
	bb_set_gen12(iegd_platform_from_fd(fd) == IEGD_TEST_PLATFORM_TGL);
	atomic_store(&load_running, 1);
	if (pthread_create(&load_thread_id, NULL, gpu_load_thread, NULL) != 0) {
		atomic_store(&load_running, 0);
		return -1;
	}
	load_active = 1;
	return 0;
}

static void gpu_load_stop(void)
{
	if (!load_active) {
		return;
	}
	atomic_store(&load_running, 0);
	pthread_join(load_thread_id, NULL);
	load_active = 0;
}

/*
 * Helper: RC6 residency percentage between two snapshots.
 *
 * RC6 residency is a monotonic millisecond counter; the busy fraction over an
 * interval is Δresidency / Δwall-time.  Returns -1.0 if the interval is empty.
 */
static double rc6_percent(const struct iegd_telemetry_snapshot_user *a, const struct iegd_telemetry_snapshot_user *b)
{
	uint64_t d_rc6 = b->rc6_residency_ms - a->rc6_residency_ms;
	uint64_t d_ns = b->timestamp_ns - a->timestamp_ns;
	double pct = 0.0;

	if (d_ns == 0) {
		return -1.0;
	}

	pct = 100.0 * (double)d_rc6 / ((double)d_ns / 1e6);
	return pct > 100.0 ? 100.0 : pct;
}

/*
 * Test runner helper
 */
static void test_start(const char *name)
{
	test_stats.total++;
	printf("\n[TEST %d] %s\n", test_stats.total, name);
	printf("────────────────────────────────────────────────────────────\n");
}

static void test_pass(void)
{
	test_stats.passed++;
	printf("%s Test passed\n", PASS);
}

static void test_fail(const char *reason)
{
	test_stats.failed++;
	printf("%s Test failed: %s\n", FAIL, reason);
}

static void test_warn(const char *message)
{
	test_stats.warnings++;
	printf("%s Warning: %s\n", WARN, message);
}

/*
 * Test 1: Device Access
 */
static void test_device_access(void)
{
	test_start("Device Access");

	device_fd = open("/dev/iegd", O_RDWR);
	if (device_fd < 0) {
		test_fail(err_str(errno));
		printf("%s Hint: Load driver with 'sudo insmod iegd.ko'\n", INFO);
		return;
	}

	printf("%s Device /dev/iegd opened successfully (fd=%d)\n", PASS, device_fd);
	test_pass();
}

/*
 * Test 2: Platform Detection
 */
static void test_platform_detection(void)
{
	test_start("Platform Detection");

	if (device_fd < 0) {
		test_fail("Device not opened");
		return;
	}

	struct iegd_telemetry_snapshot_user snap;
	memset(&snap, 0, sizeof(snap));

	if (ioctl(device_fd, IEGD_IOCTL_GET_TELEMETRY, &snap) < 0) {
		test_fail(err_str(errno));
		return;
	}

	printf("%s Platform:  %s\n", INFO, snap.platform_name);
	printf("%s Device ID: 0x%04x\n", INFO, snap.device_id);
	printf("%s GTs:       %u\n", INFO, snap.num_gts);

	if (strlen(snap.platform_name) == 0) {
		test_warn("Platform name is empty");
	}

	if (snap.device_id == 0) {
		test_warn("Device ID is zero");
	}

	test_pass();
}

/*
 * Test 3: Power Measurement
 */
static void test_pmt_power(void)
{
	test_start("Power Measurement (RAPL)");

	if (device_fd < 0) {
		test_fail("Device not opened");
		return;
	}

	/* Idle power: prime the baseline, then sample across an idle interval. */
	read_rapl_power();
	sleep_s(1);
	double idle_power = read_rapl_power();

	/* Load power: sample across a sustained blitter interval. */
	double load_power = -1.0;
	if (gpu_load_start(device_fd, LOAD_ENGINE_BLITTER) == 0) {
		read_rapl_power();
		sleep_s(1);
		load_power = read_rapl_power();
		gpu_load_stop();
	} else {
		test_warn("Could not start GPU load (idle-only power reading)");
	}

	if (idle_power > 0.1 && load_power >= 0.0) {
		printf("%s Package Power: idle %.2f W  ->  load %.2f W\n", INFO, idle_power, load_power);
	} else if (idle_power > 0.1) {
		printf("%s Package Power: idle %.2f W  ->  load unavailable\n", INFO, idle_power);
	} else {
		printf("%s Package Power: idle 0.00 W (RAPL unavailable or GPU idle)\n", INFO);
	}

	if (idle_power <= 0.1) {
		test_warn("RAPL unavailable or GPU idle");
	}

	test_pass();
}

/*
 * Test 4: Frequency Monitoring (RPS registers via snapshot)
 */
static void test_frequency(void)
{
	test_start("GPU Frequency");

	if (device_fd < 0) {
		test_fail("Device not opened");
		return;
	}

	struct iegd_telemetry_snapshot_user idle, load;

	/* Let the GT settle into RC6 so the idle CAGF read is genuinely low
	 * (a preceding load test may have left the GT warm). */
	sleep_s(1);

	/* Idle sample. */
	memset(&idle, 0, sizeof(idle));
	if (ioctl(device_fd, IEGD_IOCTL_GET_TELEMETRY, &idle) < 0) {
		test_fail(err_str(errno));
		return;
	}

	/* Load sample: let a sustained blitter workload ramp the frequency. */
	memset(&load, 0, sizeof(load));
	if (gpu_load_start(device_fd, LOAD_ENGINE_BLITTER) == 0) {
		sleep_s(1);
		if (ioctl(device_fd, IEGD_IOCTL_GET_TELEMETRY, &load) < 0) {
			gpu_load_stop();
			test_fail(err_str(errno));
			return;
		}
		gpu_load_stop();
	} else {
		test_warn("Could not start GPU load (idle-only frequency reading)");
	}

	printf("%s Actual Freq:    idle %u MHz  ->  load %u MHz\n", INFO, idle.freq_actual_mhz, load.freq_actual_mhz);
	printf("%s Requested Freq: idle %u MHz  ->  load %u MHz\n", INFO, idle.freq_requested_mhz, load.freq_requested_mhz);
	printf("%s Range:          %u-%u MHz (RPe %u, RPa %u)\n", INFO, idle.freq_min_mhz, idle.freq_max_mhz,
		   idle.freq_rpe_mhz, idle.freq_rpa_mhz);
	printf("%s SLPC operating: %u-%u MHz\n", INFO, idle.freq_min_op_mhz, idle.freq_max_op_mhz);

	if (load.freq_actual_mhz <= idle.freq_actual_mhz) {
		test_warn("Frequency did not ramp under load (load too light or GPU idle)");
	}

	test_pass();
}

/*
 * Test 5: Package Temperature (sysfs x86_pkg_temp)
 *
 * Xe2 iGPU has no GPU-die sensor; the package temperature is the only
 * reliable reading and is provided by the kernel thermal subsystem.
 */
static void test_temperature(void)
{
	test_start("Package Temperature (sysfs)");

	/* Let the package cool toward its idle floor, then sample. */
	sleep_s(1);
	int idle_temp = read_package_temp();

	/*
	 * Load sample: the x86_pkg_temp sensor covers the whole CPU+GPU package,
	 * so a sustained GPU workload warms it.  Thermal mass is large relative to
	 * a short test, so the rise is reported informationally, not asserted.
	 */
	int load_temp = -1;
	if (gpu_load_start(device_fd, LOAD_ENGINE_BLITTER) == 0) {
		sleep_s(3);
		load_temp = read_package_temp();
		gpu_load_stop();
	} else {
		test_warn("Could not start GPU load (idle-only temperature reading)");
	}

	if (idle_temp >= 0 && load_temp >= 0) {
		printf("%s Package Temperature: idle %d C  ->  load %d C\n", INFO, idle_temp, load_temp);
		if (idle_temp > 100 || load_temp > 100) {
			test_warn("Temperature is very high!");
		}
	} else if (idle_temp >= 0) {
		printf("%s Package Temperature: idle %d C  ->  load unavailable\n", INFO, idle_temp);
		if (idle_temp > 100) {
			test_warn("Temperature is very high!");
		}
	} else {
		printf("%s Package Temperature: unavailable\n", INFO);
		test_warn("x86_pkg_temp thermal zone not found");
	}

	test_pass();
}

/*
 * Test 6: Throttle Reasons (GT0_PERF_LIMIT_REASONS via snapshot)
 */
static void test_throttle(void)
{
	test_start("Throttle Reasons");

	if (device_fd < 0) {
		test_fail("Device not opened");
		return;
	}

	struct iegd_telemetry_snapshot_user snap;
	memset(&snap, 0, sizeof(snap));

	if (ioctl(device_fd, IEGD_IOCTL_GET_TELEMETRY, &snap) < 0) {
		test_fail(err_str(errno));
		return;
	}

	printf("%s Throttle: 0x%08x (%s)\n", INFO, snap.throttle_reasons, decode_throttle(snap.throttle_reasons));

	test_pass();
}

/*
 * Test 7: GPU Utilization (overall busy = max engine util)
 */
static void test_gpu_utilization(void)
{
	test_start("GPU Utilization");

	if (device_fd < 0) {
		test_fail("Device not opened");
		return;
	}

	struct iegd_telemetry_snapshot_user idle, load;

	/* Idle read (a prior sample primes the counter deltas). */
	memset(&idle, 0, sizeof(idle));
	ioctl(device_fd, IEGD_IOCTL_GET_TELEMETRY, &idle);
	sleep_s(1);
	memset(&idle, 0, sizeof(idle));
	if (ioctl(device_fd, IEGD_IOCTL_GET_TELEMETRY, &idle) < 0) {
		test_fail(err_str(errno));
		return;
	}

	/* Load read: sample busy across a sustained blitter interval. */
	memset(&load, 0, sizeof(load));
	if (gpu_load_start(device_fd, LOAD_ENGINE_BLITTER) == 0) {
		sleep_ms(300);
		ioctl(device_fd, IEGD_IOCTL_GET_TELEMETRY, &load); /* prime deltas under load */
		sleep_s(1);
		if (ioctl(device_fd, IEGD_IOCTL_GET_TELEMETRY, &load) < 0) {
			gpu_load_stop();
			test_fail(err_str(errno));
			return;
		}
		gpu_load_stop();
	} else {
		test_warn("Could not start GPU load (idle-only utilization reading)");
	}

	printf("%s GPU Busy: idle %u%%  ->  load %u%%\n", INFO, idle.gpu_busy_pct, load.gpu_busy_pct);

	if (load.gpu_busy_pct > 100 || idle.gpu_busy_pct > 100) {
		test_warn("GPU busy exceeds 100%");
	}
	if (load.gpu_busy_pct <= idle.gpu_busy_pct) {
		test_warn("GPU busy did not climb under load (load too light or counters not working)");
	}

	test_pass();
}

/*
 * engine_util_under_load - Sample per-engine utilization idle vs. a sustained
 * workload on @engine, then print each engine idle -> load and warn if the
 * driven engine did not climb.  Shared by the blitter and render sub-tests.
 */
static void engine_util_under_load(enum load_engine engine, int driven_engine, const char *driven_name)
{
	struct iegd_telemetry_snapshot_user idle, load;

	/* Idle read (a prior sample primes the counter deltas). */
	memset(&idle, 0, sizeof(idle));
	ioctl(device_fd, IEGD_IOCTL_GET_TELEMETRY, &idle);
	sleep_s(1);
	memset(&idle, 0, sizeof(idle));
	if (ioctl(device_fd, IEGD_IOCTL_GET_TELEMETRY, &idle) < 0) {
		test_fail(err_str(errno));
		return;
	}

	/* Load read: sample across a sustained busy interval on @engine. */
	memset(&load, 0, sizeof(load));
	if (gpu_load_start(device_fd, engine) == 0) {
		sleep_ms(300);
		ioctl(device_fd, IEGD_IOCTL_GET_TELEMETRY, &load); /* prime deltas under load */
		sleep_s(1);
		if (ioctl(device_fd, IEGD_IOCTL_GET_TELEMETRY, &load) < 0) {
			gpu_load_stop();
			test_fail(err_str(errno));
			return;
		}
		gpu_load_stop();
	} else {
		test_warn("Could not start GPU load (idle-only engine reading)");
	}

	printf("%s Driving %s engine\n", INFO, driven_name);
	printf("%s RCS0 (Render):  idle %3u%%  ->  load %3u%%\n", INFO, idle.engines[IEGD_ENGINE_RENDER].utilization_pct,
		   load.engines[IEGD_ENGINE_RENDER].utilization_pct);
	printf("%s BCS0 (Copy):    idle %3u%%  ->  load %3u%%\n", INFO, idle.engines[IEGD_ENGINE_COPY].utilization_pct,
		   load.engines[IEGD_ENGINE_COPY].utilization_pct);

	if (load.engines[driven_engine].utilization_pct <= idle.engines[driven_engine].utilization_pct) {
		test_warn("Driven engine did not climb under load (load too light or counters not working)");
	}

	test_pass();
}

/*
 * Test 8: Per-Engine Utilization under blitter load (Real Hardware Counters)
 *
 * Sampled idle then under a sustained blitter workload.  The copy engine
 * (BCS0), which the load generator drives, should climb well above idle while
 * the render engine stays low.
 */
static void test_engine_utilization_blitter(void)
{
	test_start("Per-Engine Utilization (Blitter Load)");

	if (device_fd < 0) {
		test_fail("Device not opened");
		return;
	}

	engine_util_under_load(LOAD_ENGINE_BLITTER, IEGD_ENGINE_COPY, "blitter (BCS0)");
}

/*
 * Test 9: Per-Engine Utilization under render load (Real Hardware Counters)
 *
 * Sampled idle then under a sustained render (3D copy) workload.  The render
 * engine (RCS0) should climb well above idle while the copy engine stays low.
 */
static void test_engine_utilization_render(void)
{
	test_start("Per-Engine Utilization (Render Load)");

	if (device_fd < 0) {
		test_fail("Device not opened");
		return;
	}

	engine_util_under_load(LOAD_ENGINE_RENDER, IEGD_ENGINE_RENDER, "render (RCS0)");
}

/*
 * Test 10: Device & Driver Identity
 *
 * Static identity fields the ioctl fills from the PCI device and the driver
 * build: vendor/device ID, PCI revision, driver version string, GT count, and
 * the running GT-reset count.  No load dimension — these do not vary with GPU
 * activity.
 */
static void test_device_identity(void)
{
	test_start("Device & Driver Identity");

	if (device_fd < 0) {
		test_fail("Device not opened");
		return;
	}

	struct iegd_telemetry_snapshot_user snap;
	memset(&snap, 0, sizeof(snap));

	if (ioctl(device_fd, IEGD_IOCTL_GET_TELEMETRY, &snap) < 0) {
		test_fail(err_str(errno));
		return;
	}

	printf("%s Driver Version: %s\n", INFO, snap.driver_version);
	printf("%s Vendor:Device:  0x%04x:0x%04x (rev 0x%02x)\n", INFO, snap.vendor_id, snap.device_id, snap.revision);
	printf("%s GTs:            %u\n", INFO, snap.num_gts);
	printf("%s GT Resets:      %u\n", INFO, snap.reset_count);

	if (strlen(snap.driver_version) == 0) {
		test_warn("Driver version string is empty");
	}
	if (snap.vendor_id != 0x8086) {
		test_warn("Vendor ID is not Intel (0x8086)");
	}
	if (snap.num_gts == 0) {
		test_warn("GT count is zero");
	}
	if (snap.reset_count > 0) {
		printf("%s GT has been reset %u time(s) since driver load\n", INFO, snap.reset_count);
	}

	test_pass();
}

/*
 * Test 11: GuC Firmware Version
 *
 * The GuC firmware version parsed from the CSS header at load.  A successfully
 * booted GuC reports a non-zero major version; all-zero means firmware was not
 * loaded (the utilization/frequency-policy paths depend on it).
 */
static void test_guc_firmware(void)
{
	test_start("GuC Firmware Version");

	if (device_fd < 0) {
		test_fail("Device not opened");
		return;
	}

	struct iegd_telemetry_snapshot_user snap;
	memset(&snap, 0, sizeof(snap));

	if (ioctl(device_fd, IEGD_IOCTL_GET_TELEMETRY, &snap) < 0) {
		test_fail(err_str(errno));
		return;
	}

	printf("%s GuC Firmware: %u.%u.%u\n", INFO, snap.guc_fw_major, snap.guc_fw_minor, snap.guc_fw_patch);

	if (snap.guc_fw_major == 0 && snap.guc_fw_minor == 0 && snap.guc_fw_patch == 0) {
		test_warn("GuC firmware version is 0.0.0 (firmware not loaded?)");
	}

	test_pass();
}

/*
 * Test 12: GPU Memory (device-wide committed vs. total)
 *
 * mem_total_bytes is the GGTT-addressable size; mem_used_bytes is the sum of
 * committed GPUVM memory across all contexts.  The load generator allocates its
 * source/destination/batch buffers, so committed memory should rise while a
 * workload is active and fall back once it stops.
 */
static void test_gpu_memory(void)
{
	test_start("GPU Memory");

	if (device_fd < 0) {
		test_fail("Device not opened");
		return;
	}

	struct iegd_telemetry_snapshot_user idle, load;

	/* Idle sample. */
	memset(&idle, 0, sizeof(idle));
	if (ioctl(device_fd, IEGD_IOCTL_GET_TELEMETRY, &idle) < 0) {
		test_fail(err_str(errno));
		return;
	}

	/* Load sample: the generator's GPUVMs add to device-wide committed memory. */
	memset(&load, 0, sizeof(load));
	if (gpu_load_start(device_fd, LOAD_ENGINE_BLITTER) == 0) {
		sleep_ms(300); /* let the load thread finish its allocations */
		if (ioctl(device_fd, IEGD_IOCTL_GET_TELEMETRY, &load) < 0) {
			gpu_load_stop();
			test_fail(err_str(errno));
			return;
		}
		gpu_load_stop();
	} else {
		test_warn("Could not start GPU load (idle-only memory reading)");
	}

	printf("%s Total (GGTT):   %llu MB\n", INFO, (unsigned long long)(idle.mem_total_bytes >> 20));
	printf("%s Committed:      idle %llu KB  ->  load %llu KB\n", INFO, (unsigned long long)(idle.mem_used_bytes >> 10),
		   (unsigned long long)(load.mem_used_bytes >> 10));

	if (idle.mem_total_bytes == 0) {
		test_warn("Total GGTT size reported as zero");
	}
	if (idle.mem_used_bytes > idle.mem_total_bytes) {
		test_warn("Committed memory exceeds total GGTT size");
	}
	if (load.mem_used_bytes <= idle.mem_used_bytes) {
		test_warn("Committed memory did not rise under load (allocations not accounted?)");
	}

	test_pass();
}

/*
 * Test 13: GT Geometry Topology (DSS / EU counts)
 *
 * num_dss / eus_per_dss / total_eus are decoded from the GT geometry fuses.
 * They are static, so a single read must return a self-consistent, non-zero
 * geometry (total_eus == num_dss * eus_per_dss).  On PTL (0xb0b0) the fuses
 * report 4 DSS x 8 EU = 32 EUs.
 */
static void test_gpu_topology(void)
{
	test_start("GT Geometry Topology");

	if (device_fd < 0) {
		test_fail("Device not opened");
		return;
	}

	struct iegd_telemetry_snapshot_user snap;
	memset(&snap, 0, sizeof(snap));

	if (ioctl(device_fd, IEGD_IOCTL_GET_TELEMETRY, &snap) < 0) {
		test_fail(err_str(errno));
		return;
	}

	printf("%s DSS (Xe-cores): %u\n", INFO, snap.num_dss);
	printf("%s EUs per DSS:    %u\n", INFO, snap.eus_per_dss);
	printf("%s Total EUs:      %u\n", INFO, snap.total_eus);

	if (snap.num_dss == 0 || snap.eus_per_dss == 0) {
		test_warn("Topology reads zero (fuse read failed?)");
	}
	if (snap.total_eus != snap.num_dss * snap.eus_per_dss) {
		test_fail("total_eus != num_dss * eus_per_dss");
		return;
	}

	test_pass();
}

/*
 * Test 14: Idle vs. Load State (RC6 residency / C-state / frequency)
 *
 * With no work the GT should sit in RC6 (C6, residency near 100%, low freq);
 * under a sustained blitter workload the C-state should flip to C0, RC6
 * residency should collapse (the counter freezes while busy), and the actual
 * frequency should ramp.  Both halves are shown side by side.
 */
static void test_idle_vs_load_state(void)
{
	struct iegd_telemetry_snapshot_user a, b, idle_snap, load_snap;
	double rc6_idle = 0.0, rc6_load = 0.0;

	test_start("Idle vs. Load State (RC6 / C-state)");

	if (device_fd < 0) {
		test_fail("Device not opened");
		return;
	}

	/* Idle interval. */
	memset(&a, 0, sizeof(a));
	memset(&b, 0, sizeof(b));
	if (ioctl(device_fd, IEGD_IOCTL_GET_TELEMETRY, &a) < 0) {
		test_fail(err_str(errno));
		return;
	}
	sleep_s(1);
	if (ioctl(device_fd, IEGD_IOCTL_GET_TELEMETRY, &b) < 0) {
		test_fail(err_str(errno));
		return;
	}
	rc6_idle = rc6_percent(&a, &b);
	idle_snap = b;

	/* Load interval on the blitter. */
	rc6_load = -1.0;
	memset(&load_snap, 0, sizeof(load_snap));
	if (gpu_load_start(device_fd, LOAD_ENGINE_BLITTER) == 0) {
		sleep_ms(300);
		if (ioctl(device_fd, IEGD_IOCTL_GET_TELEMETRY, &a) < 0) {
			gpu_load_stop();
			test_fail(err_str(errno));
			return;
		}
		sleep_s(1);
		if (ioctl(device_fd, IEGD_IOCTL_GET_TELEMETRY, &b) < 0) {
			gpu_load_stop();
			test_fail(err_str(errno));
			return;
		}
		gpu_load_stop();
		rc6_load = rc6_percent(&a, &b);
		load_snap = b;
	} else {
		test_warn("Could not start GPU load (idle-only state reading)");
	}

	printf("%s RC6 residency:  idle %.1f%%  ->  load %.1f%%\n", INFO, rc6_idle, rc6_load);
	printf("%s GT C-state:     idle %s  ->  load %s\n", INFO, idle_snap.gt_cstate == 3 ? "C6 (idle)" : "C0 (active)",
		   load_snap.gt_cstate == 3 ? "C6 (idle)" : "C0 (active)");
	printf("%s Actual Freq:    idle %u MHz  ->  load %u MHz\n", INFO, idle_snap.freq_actual_mhz,
		   load_snap.freq_actual_mhz);

	if (idle_snap.gt_cstate != 3) {
		test_warn("GT not in C6 at idle (background activity?)");
	}
	if (rc6_idle >= 0.0 && rc6_idle < 50.0) {
		test_warn("RC6 residency low at idle (background activity?)");
	}
	if (load_snap.gt_cstate != 0) {
		test_warn("GT not in C0 under load (load too light or not submitting?)");
	}
	if (rc6_load >= 0.0 && rc6_load > 50.0) {
		test_warn("RC6 residency still high under load (GT not staying busy?)");
	}

	test_pass();
}

/*
 * Test Summary
 */
static void print_summary(void)
{
	printf("\n");
	printf("════════════════════════════════════════════════════════════\n");
	printf("  Test Summary\n");
	printf("════════════════════════════════════════════════════════════\n");
	printf("  Total Tests:  %d\n", test_stats.total);
	printf("  Passed:       %s %d\n", PASS, test_stats.passed);
	printf("  Failed:       %s %d\n", test_stats.failed > 0 ? FAIL : PASS, test_stats.failed);
	printf("  Warnings:     %s %d\n", test_stats.warnings > 0 ? WARN : PASS, test_stats.warnings);
	printf("════════════════════════════════════════════════════════════\n");

	if (test_stats.failed == 0 && test_stats.warnings == 0) {
		printf("\n%s All tests passed with no warnings!\n\n", PASS);
	} else if (test_stats.failed == 0) {
		printf("\n%s All tests passed with %d warning(s)\n", PASS, test_stats.warnings);
		printf("%s Warnings are normal for idle GPU systems\n\n", INFO);
	} else {
		printf("\n%s %d test(s) failed\n\n", FAIL, test_stats.failed);
	}
}

/*
 * Main
 */
int main(int argc, char *argv[])
{
	/* Parse arguments */
	if (argc > 1 && (strcmp(argv[1], "-h") == 0 || strcmp(argv[1], "--help") == 0)) {
		printf("Usage: %s [OPTIONS]\n", argv[0]);
		printf("\nOptions:\n");
		printf("  -h, --help     Show this help\n");
		printf("\n");
		return 0;
	}

	printf("\n");
	printf("════════════════════════════════════════════════════════════\n");
	printf("  IEGD Telemetry Test Suite\n");
	printf("  Testing: PMT, PMU, Real Per-Engine Utilization\n");
	printf("════════════════════════════════════════════════════════════\n");

	/* Run all tests */
	test_device_access();
	if (device_fd >= 0) {
		test_platform_detection();
		test_device_identity();
		test_guc_firmware();
		test_pmt_power();
		test_frequency();
		test_temperature();
		test_throttle();
		test_gpu_utilization();
		test_engine_utilization_blitter();
		test_engine_utilization_render();
		test_gpu_memory();
		test_gpu_topology();
		test_idle_vs_load_state();
	}

	/* Print summary */
	print_summary();

	/* Cleanup */
	if (device_fd >= 0) {
		close(device_fd);
	}

	return test_stats.failed > 0 ? 1 : 0;
}
