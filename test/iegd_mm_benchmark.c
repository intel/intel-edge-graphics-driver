/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 */

#define _GNU_SOURCE

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <errno.h>
#include <stdint.h>
#include <string.h>
#include <time.h>
#include <math.h>
#include <sys/random.h>
#include <pthread.h>
#include "iegd_ioctl.h"
#include "debug.h"

static double timespec_to_ms(struct timespec *start, struct timespec *end)
{
	time_t sec = end->tv_sec - start->tv_sec;
	long nsec = end->tv_nsec - start->tv_nsec;

	if (nsec < 0) {
		sec -= 1;
		nsec += 1000000000L;
	}

	return sec * 1000.0 + nsec / 1e6;
}

static double mb_per_sec(size_t buf_size, double ms)
{
	if (isnan(ms) || ms <= 0.0)
		return 0.0;
	double mb = (double)buf_size / (1024.0 * 1024.0);
	return mb / (ms / 1000.0);
}

struct test_buf
{
	const char *name;
	u32 handle;
	void *addr;
};

static int alloc_and_map(int fd, u32 flags, size_t buf_size, struct test_buf *buf)
{
	struct iegd_alloc_gpuvm alloc_args;
	int ret = 0;

	memset(&alloc_args, 0, sizeof(alloc_args));
	if (buf_size > UINT32_MAX) {
		ERR("alloc_and_map (%s): size %zu exceeds 32-bit limit\n", buf->name, buf_size);
		return -1;
	}
	alloc_args.size = (u32)buf_size;
	alloc_args.vma_alignment = 4096;
	alloc_args.flags = flags;

	ret = ioctl(fd, IEGD_IOCTL_ALLOC_GPUVM, &alloc_args);
	if (ret < 0) {
		ERR("IEGD_IOCTL_ALLOC_GPUVM (%s) failed: %s\n", buf->name, strerror(errno));
		return -1;
	}

	buf->handle = alloc_args.handle;
	buf->addr = mmap(NULL, buf_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, alloc_args.handle);
	if (buf->addr == MAP_FAILED) {
		ERR("mmap (%s) failed: %s\n", buf->name, strerror(errno));
		struct iegd_close_gpuvm free_args = {.handle = alloc_args.handle};
		ioctl(fd, IEGD_IOCTL_CLOSE_GPUVM, &free_args);
		return -1;
	}

	return 0;
}

static void free_and_unmap(int fd, size_t buf_size, struct test_buf *buf)
{
	munmap(buf->addr, buf_size);
	struct iegd_close_gpuvm free_args = {.handle = buf->handle};
	ioctl(fd, IEGD_IOCTL_CLOSE_GPUVM, &free_args);
}

struct thread_arg
{
	volatile unsigned int *base;
	size_t start;
	size_t end;
	unsigned int pattern;
};

static void *thread_write(void *arg)
{
	struct thread_arg *ta = arg;
	volatile unsigned int *p = ta->base;

	for (size_t i = ta->start; i < ta->end; i++)
		p[i] = ta->pattern;

	return NULL;
}

static double mt_write_test(void *addr, size_t count, unsigned int pattern, int nthreads)
{
	pthread_t *threads = malloc(nthreads * sizeof(pthread_t));
	struct thread_arg *args = malloc(nthreads * sizeof(struct thread_arg));
	struct timespec t0, t1;
	size_t per_thread = count / nthreads;
	int created = 0;

	if (!threads || !args) {
		ERR("mt_write_test: allocation failed\n");
		free(threads);
		free(args);
		return NAN;
	}

	for (int t = 0; t < nthreads; t++) {
		args[t].base = (volatile unsigned int *)addr;
		args[t].start = t * per_thread;
		args[t].end = (t == nthreads - 1) ? count : (t + 1) * per_thread;
		args[t].pattern = pattern;
	}

	clock_gettime(CLOCK_MONOTONIC, &t0);
	for (int t = 0; t < nthreads; t++) {
		if (pthread_create(&threads[t], NULL, thread_write, &args[t]) != 0) {
			ERR("mt_write_test: pthread_create failed for thread %d\n", t);
			break;
		}
		created++;
	}
	for (int t = 0; t < created; t++)
		pthread_join(threads[t], NULL);
	clock_gettime(CLOCK_MONOTONIC, &t1);

	free(threads);
	free(args);

	if (created < nthreads)
		return NAN;

	return timespec_to_ms(&t0, &t1);
}

int main(void)
{
	int fd = 0;
	struct test_buf wb = {.name = "WB"};
	struct test_buf wc = {.name = "WC"};
	struct timespec t0, t1;
	double wb_write_ms = NAN, wc_write_ms = NAN;
	double wb_read_ms = NAN, wc_read_ms = NAN;
	double wb_rw_ms = NAN, wc_rw_ms = NAN;
	double wb_rand_ms = NAN, wc_rand_ms = NAN;
	volatile unsigned int *p = NULL;
	size_t i = 0;
	unsigned int pattern = 0;
	unsigned int sink = 0; /* prevent read optimization */

	/* Buffer size: min(256 MB, 1/8 of physical RAM) */
	long pages = sysconf(_SC_PHYS_PAGES);
	long page_size = sysconf(_SC_PAGE_SIZE);
	if (pages <= 0 || page_size <= 0) {
		ERR("Failed to query physical memory\n");
		return 1;
	}
	size_t ram_eighth = ((size_t)pages / 8) * (size_t)page_size;
	size_t max_size = 256UL * 1024 * 1024;
	size_t min_size = (size_t)page_size;
	size_t buf_size = ram_eighth < max_size ? ram_eighth : max_size;
	if (buf_size < min_size)
		buf_size = min_size;
	size_t count = buf_size / sizeof(unsigned int);

	INFO("IEGD Memory Performance Test\n");
	INFO("=============================\n");
	INFO("Physical RAM: %lu MB\n", (unsigned long)pages * (unsigned long)page_size / (1024UL * 1024));
	INFO("Buffer size:  %lu MB (min of 256 MB, 1/8 RAM)\n\n", (unsigned long)buf_size / (1024UL * 1024));

	/* Seed random pattern; loop to handle EINTR and partial reads, fall back to
	 * clock_gettime() if getrandom() is unavailable. */
	{
		size_t grnd_filled = 0;

		while (grnd_filled < sizeof(pattern)) {
			ssize_t ret = getrandom((char *)&pattern + grnd_filled, sizeof(pattern) - grnd_filled, 0);
			if (ret > 0) {
				grnd_filled += (size_t)ret;
				continue;
			}
			if (ret < 0 && errno == EINTR) {
				continue;
			}
			/* Unavailable — fall back to time-based seed */
			{
				struct timespec ts;

				ERR("getrandom failed (errno=%d); falling back to time-based seed\n", errno);
				if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0) {
					pattern = (unsigned int)((uint64_t)ts.tv_sec ^ (uint64_t)ts.tv_nsec);
				} else {
					{
						uint64_t ts_fb = (uint64_t)time(NULL);

						pattern = (unsigned int)(ts_fb ^ (ts_fb >> 32));
					}
				}
			}
			break;
		}
	}
	INFO("Random pattern: 0x%08x\n\n", pattern);

	fd = open("/dev/iegd", O_RDWR);
	if (fd < 0) {
		ERR("Failed to open /dev/iegd: %s\n", strerror(errno));
		return 1;
	}

	/* Allocate both buffers */
	INFO("Allocating WB buffer (%lu MB)...\n", (unsigned long)buf_size / (1024UL * 1024));
	if (alloc_and_map(fd, IEGD_ALLOC_WB, buf_size, &wb) < 0) {
		close(fd);
		return 1;
	}
	INFO("✓ WB buffer mapped at %p\n", wb.addr);

	INFO("Allocating WC buffer (%lu MB)...\n", (unsigned long)buf_size / (1024UL * 1024));
	if (alloc_and_map(fd, 0, buf_size, &wc) < 0) {
		free_and_unmap(fd, buf_size, &wb);
		close(fd);
		return 1;
	}
	INFO("✓ WC buffer mapped at %p\n\n", wc.addr);

	/* ---- Test 1: Sequential Write ---- */
	INFO("Test 1: Sequential Write\n");
	INFO("------------------------\n");

	p = (volatile unsigned int *)wb.addr;
	clock_gettime(CLOCK_MONOTONIC, &t0);
	for (i = 0; i < count; i++)
		p[i] = pattern;
	clock_gettime(CLOCK_MONOTONIC, &t1);
	wb_write_ms = timespec_to_ms(&t0, &t1);

	p = (volatile unsigned int *)wc.addr;
	clock_gettime(CLOCK_MONOTONIC, &t0);
	for (i = 0; i < count; i++)
		p[i] = pattern;
	clock_gettime(CLOCK_MONOTONIC, &t1);
	wc_write_ms = timespec_to_ms(&t0, &t1);

	INFO("  WB write: %.2f ms (%.0f MB/s)\n", wb_write_ms, mb_per_sec(buf_size, wb_write_ms));
	INFO("  WC write: %.2f ms (%.0f MB/s)\n\n", wc_write_ms, mb_per_sec(buf_size, wc_write_ms));

	/* ---- Test 2: Sequential Read ---- */
	INFO("Test 2: Sequential Read\n");
	INFO("-----------------------\n");

	p = (volatile unsigned int *)wb.addr;
	clock_gettime(CLOCK_MONOTONIC, &t0);
	for (i = 0; i < count; i++)
		sink += p[i];
	clock_gettime(CLOCK_MONOTONIC, &t1);
	wb_read_ms = timespec_to_ms(&t0, &t1);

	p = (volatile unsigned int *)wc.addr;
	clock_gettime(CLOCK_MONOTONIC, &t0);
	for (i = 0; i < count; i++)
		sink += p[i];
	clock_gettime(CLOCK_MONOTONIC, &t1);
	wc_read_ms = timespec_to_ms(&t0, &t1);

	INFO("  WB read:  %.2f ms (%.0f MB/s)\n", wb_read_ms, mb_per_sec(buf_size, wb_read_ms));
	INFO("  WC read:  %.2f ms (%.0f MB/s)\n\n", wc_read_ms, mb_per_sec(buf_size, wc_read_ms));

	/* ---- Test 3: Write + Readback ---- */
	INFO("Test 3: Write + Readback\n");
	INFO("------------------------\n");

	p = (volatile unsigned int *)wb.addr;
	clock_gettime(CLOCK_MONOTONIC, &t0);
	for (i = 0; i < count; i++) {
		p[i] = pattern;
		sink += p[i];
	}
	clock_gettime(CLOCK_MONOTONIC, &t1);
	wb_rw_ms = timespec_to_ms(&t0, &t1);

	p = (volatile unsigned int *)wc.addr;
	clock_gettime(CLOCK_MONOTONIC, &t0);
	for (i = 0; i < count; i++) {
		p[i] = pattern;
		sink += p[i];
	}
	clock_gettime(CLOCK_MONOTONIC, &t1);
	wc_rw_ms = timespec_to_ms(&t0, &t1);

	INFO("  WB r/w:   %.2f ms (%.0f MB/s)\n", wb_rw_ms, mb_per_sec(buf_size, wb_rw_ms));
	INFO("  WC r/w:   %.2f ms (%.0f MB/s)\n\n", wc_rw_ms, mb_per_sec(buf_size, wc_rw_ms));

	/* ---- Test 4: Random Write ---- */
	INFO("Test 4: Random Write\n");
	INFO("--------------------\n");

	/*
	 * Generate pseudo-random indices using a full-period LCG (Linear
	 * Congruential Generator).  By the Hull-Dobell theorem, the LCG
	 *     next = (a * prev + c) % m
	 * visits every value in [0, m) exactly once when:
	 *   - m is a power of 2
	 *   - c is odd (coprime with m)
	 *   - a ≡ 1 (mod 4)
	 *
	 * rand_count is rounded down to the nearest power of 2 so the
	 * bitmask (rand_count - 1) produces valid indices.
	 *
	 * This replaces a Fisher-Yates shuffled index array, eliminating
	 * the ~512 MB allocation that was needed for a 256 MB buffer.
	 */
	uint64_t rand_count = count;

	/* Round down to largest power of 2 <= count */
	if (rand_count != 0) {
		rand_count |= rand_count >> 1;
		rand_count |= rand_count >> 2;
		rand_count |= rand_count >> 4;
		rand_count |= rand_count >> 8;
		rand_count |= rand_count >> 16;
		rand_count |= rand_count >> 32;
		rand_count = rand_count - (rand_count >> 1);
	}

	size_t rand_bytes = (size_t)rand_count * sizeof(unsigned int);
	uint64_t lcg_a = UINT64_C(4) * 274177 + 1;			/* 1096709, ≡ 1 mod 4 */
	uint64_t lcg_c = UINT64_C(1442695040888963407) | 1; /* large odd constant */
	uint64_t lcg_idx = 0;

	if (rand_count < 2) {
		ERR("Buffer too small for random write test\n");
		free_and_unmap(fd, buf_size, &wc);
		free_and_unmap(fd, buf_size, &wb);
		close(fd);
		return 1;
	}

	INFO("  (writing %lu MB in pseudo-random order, zero extra allocation)\n",
		 (unsigned long)rand_bytes / (1024UL * 1024));

	lcg_idx = 0;
	p = (volatile unsigned int *)wb.addr;
	clock_gettime(CLOCK_MONOTONIC, &t0);
	for (i = 0; i < rand_count; i++) {
		lcg_idx = (lcg_a * lcg_idx + lcg_c) & (rand_count - 1);
		p[lcg_idx] = pattern;
	}
	clock_gettime(CLOCK_MONOTONIC, &t1);
	wb_rand_ms = timespec_to_ms(&t0, &t1);

	lcg_idx = 0;
	p = (volatile unsigned int *)wc.addr;
	clock_gettime(CLOCK_MONOTONIC, &t0);
	for (i = 0; i < rand_count; i++) {
		lcg_idx = (lcg_a * lcg_idx + lcg_c) & (rand_count - 1);
		p[lcg_idx] = pattern;
	}
	clock_gettime(CLOCK_MONOTONIC, &t1);
	wc_rand_ms = timespec_to_ms(&t0, &t1);

	INFO("  WB random: %.2f ms (%.0f MB/s)\n", wb_rand_ms, mb_per_sec(rand_bytes, wb_rand_ms));
	INFO("  WC random: %.2f ms (%.0f MB/s)\n\n", wc_rand_ms, mb_per_sec(rand_bytes, wc_rand_ms));

	/* ---- Test 5: Multi-threaded Sequential Write ---- */
	int ncpus = (int)sysconf(_SC_NPROCESSORS_ONLN);
	if (ncpus < 1)
		ncpus = 1;

	/* Build deduplicated, sorted thread count list: {1, 2, 4, ncpus} */
	int candidates[] = {1, 2, 4, ncpus};
	int thread_counts[4];
	int num_tests = 0;
	for (int c = 0; c < 4; c++) {
		int dup = 0;
		for (int d = 0; d < num_tests; d++) {
			if (thread_counts[d] == candidates[c]) {
				dup = 1;
				break;
			}
		}
		if (!dup)
			thread_counts[num_tests++] = candidates[c];
	}
	/* Simple insertion sort */
	for (int a = 1; a < num_tests; a++) {
		int key = thread_counts[a];
		int b = a - 1;
		while (b >= 0 && thread_counts[b] > key) {
			thread_counts[b + 1] = thread_counts[b];
			b--;
		}
		thread_counts[b + 1] = key;
	}

	double mt_wb_ms[4], mt_wc_ms[4];
	int mt_threads[4];

	INFO("Test 5: Multi-threaded Sequential Write\n");
	INFO("---------------------------------------\n");
	INFO("  Online CPUs: %d\n", ncpus);

	for (int t = 0; t < num_tests; t++) {
		int nth = thread_counts[t];
		mt_threads[t] = nth;
		mt_wb_ms[t] = mt_write_test(wb.addr, count, pattern, nth);
		mt_wc_ms[t] = mt_write_test(wc.addr, count, pattern, nth);
		if (isnan(mt_wb_ms[t]) || isnan(mt_wc_ms[t])) {
			INFO("  %2d thread(s): FAILED\n", nth);
		} else if (mt_wc_ms[t] == 0.0) {
			INFO("  %2d thread(s): WB %8.2f ms  WC 0.00 ms  ratio N/A\n", nth, mt_wb_ms[t]);
		} else {
			INFO("  %2d thread(s): WB %8.2f ms (%5.0f MB/s)  WC %8.2f ms (%5.0f MB/s)  ratio %.2fx\n", nth, mt_wb_ms[t],
				 mb_per_sec(buf_size, mt_wb_ms[t]), mt_wc_ms[t], mb_per_sec(buf_size, mt_wc_ms[t]),
				 mt_wb_ms[t] / mt_wc_ms[t]);
		}
	}
	INFO("\n");

	/* Prevent compiler from optimizing out reads */
	if (sink == 0xDEAD)
		printf("%u", sink);

	/* ---- Summary Table ---- */
	INFO("==========================================================\n");
	INFO("  %-20s %10s %10s %10s\n", "Test", "WB", "WC", "Ratio");
	INFO("----------------------------------------------------------\n");
	if (isnan(wb_write_ms) || isnan(wc_write_ms) || wc_write_ms <= 0.0) {
		INFO("  %-20s %8.2f ms %8.2f ms %8s\n", "Sequential Write", wb_write_ms, wc_write_ms, "N/A");
	} else {
		INFO("  %-20s %8.2f ms %8.2f ms %7.2fx\n", "Sequential Write", wb_write_ms, wc_write_ms,
			 wb_write_ms / wc_write_ms);
	}
	if (isnan(wb_read_ms) || isnan(wc_read_ms) || wc_read_ms <= 0.0) {
		INFO("  %-20s %8.2f ms %8.2f ms %8s\n", "Sequential Read", wb_read_ms, wc_read_ms, "N/A");
	} else {
		INFO("  %-20s %8.2f ms %8.2f ms %7.2fx\n", "Sequential Read", wb_read_ms, wc_read_ms, wb_read_ms / wc_read_ms);
	}
	if (isnan(wb_rw_ms) || isnan(wc_rw_ms) || wc_rw_ms <= 0.0) {
		INFO("  %-20s %8.2f ms %8.2f ms %8s\n", "Write + Readback", wb_rw_ms, wc_rw_ms, "N/A");
	} else {
		INFO("  %-20s %8.2f ms %8.2f ms %7.2fx\n", "Write + Readback", wb_rw_ms, wc_rw_ms, wb_rw_ms / wc_rw_ms);
	}
	if (isnan(wb_rand_ms) || isnan(wc_rand_ms) || wc_rand_ms <= 0.0) {
		INFO("  %-20s %8.2f ms %8.2f ms %8s\n", "Random Write", wb_rand_ms, wc_rand_ms, "N/A");
	} else {
		INFO("  %-20s %8.2f ms %8.2f ms %7.2fx\n", "Random Write", wb_rand_ms, wc_rand_ms, wb_rand_ms / wc_rand_ms);
	}
	INFO("----------------------------------------------------------\n");
	INFO("  %-20s %7.0f MB/s %7.0f MB/s\n", "Write throughput", mb_per_sec(buf_size, wb_write_ms),
		 mb_per_sec(buf_size, wc_write_ms));
	INFO("  %-20s %7.0f MB/s %7.0f MB/s\n", "Read throughput", mb_per_sec(buf_size, wb_read_ms),
		 mb_per_sec(buf_size, wc_read_ms));
	INFO("  %-20s %7.0f MB/s %7.0f MB/s\n", "R/W throughput", mb_per_sec(buf_size, wb_rw_ms),
		 mb_per_sec(buf_size, wc_rw_ms));
	INFO("  %-20s %7.0f MB/s %7.0f MB/s\n", "Random W throughput", mb_per_sec(rand_bytes, wb_rand_ms),
		 mb_per_sec(rand_bytes, wc_rand_ms));
	for (int t = 0; t < num_tests; t++) {
		if (isnan(mt_wb_ms[t]) || isnan(mt_wc_ms[t])) {
			INFO("  %2dT Write throughput   %10s %10s\n", mt_threads[t], "FAILED", "FAILED");
		} else {
			INFO("  %2dT Write throughput   %7.0f MB/s %7.0f MB/s\n", mt_threads[t], mb_per_sec(buf_size, mt_wb_ms[t]),
				 mb_per_sec(buf_size, mt_wc_ms[t]));
		}
	}
	INFO("==========================================================\n");
	INFO("  Ratio > 1.0 means WB is slower (WC wins)\n");
	INFO("  Ratio < 1.0 means WB is faster (WB wins)\n\n");

	/* Cleanup */
	free_and_unmap(fd, buf_size, &wc);
	free_and_unmap(fd, buf_size, &wb);
	close(fd);

	INFO("✓ Done\n");
	return 0;
}
