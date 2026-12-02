/* SPDX-License-Identifier: MIT */

/*
 * Copyright © 2025 Intel Corporation
 *
 * Unified IEGD Telemetry Monitor
 * Real-time monitoring of PMT (power/energy) and PMU (utilization)
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <signal.h>
#include <time.h>
#include <errno.h>
#include <sys/ioctl.h>
#include <iegd_ioctl.h>
#include <stdbool.h>

#define COLOR_RESET "\033[0m"
#define COLOR_BOLD "\033[1m"
#define COLOR_GREEN "\033[32m"
#define COLOR_YELLOW "\033[33m"
#define COLOR_CYAN "\033[36m"
#define COLOR_RED "\033[31m"

static volatile sig_atomic_t running = 1;
static bool json_output = false;

/*
 * err_str - Thread-safe strerror() replacement (mt-unsafe otherwise).
 * Formats into a thread-local buffer so concurrent callers never collide.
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

/*
 * sleep_ms - Sleep for the given number of milliseconds via nanosleep().
 */
static void sleep_ms(unsigned int ms)
{
	struct timespec ts = {
		.tv_sec = ms / 1000u,
		.tv_nsec = (long)(ms % 1000u) * 1000000L,
	};

	nanosleep(&ts, NULL);
}

/* RAPL power state */
static struct
{
	int rapl_fd;
	uint64_t energy_prev_uj;
	uint64_t energy_cur_uj;
	uint64_t energy_max_uj; /* wrap range from max_energy_range_uj (0 = unknown) */
	uint64_t time_prev_ms;
	uint64_t time_cur_ms;
	double power_w;
	bool valid;
} rapl_state = {.rapl_fd = -1};

/*
 * get_monotonic_ms - Get monotonic time in milliseconds
 */
static uint64_t get_monotonic_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/*
 * rapl_init - Initialize RAPL power monitoring
 */
static void rapl_init(void)
{
	/* Try intel-rapl-mmio first (more reliable on recent platforms) */
	const char *paths[] = {
		"/sys/class/powercap/intel-rapl-mmio/intel-rapl-mmio:0/energy_uj",
		"/sys/class/powercap/intel-rapl/intel-rapl:0/energy_uj",
	};

	const char *range_paths[] = {
		"/sys/class/powercap/intel-rapl-mmio/intel-rapl-mmio:0/max_energy_range_uj",
		"/sys/class/powercap/intel-rapl/intel-rapl:0/max_energy_range_uj",
	};
	int picked = 0;

	for (int i = 0; i < 2; i++) {
		rapl_state.rapl_fd = open(paths[i], O_RDONLY);
		if (rapl_state.rapl_fd >= 0) {
			picked = i;
			break;
		}
	}

	if (rapl_state.rapl_fd < 0) {
		return;
	}

	/* Counter wrap range, used to correct a wrapped delta in rapl_sample(). */
	int range_fd = open(range_paths[picked], O_RDONLY);
	if (range_fd >= 0) {
		char rbuf[64];
		ssize_t rn = read(range_fd, rbuf, sizeof(rbuf) - 1);
		if (rn > 0) {
			rbuf[rn] = '\0';
			rapl_state.energy_max_uj = strtoull(rbuf, NULL, 10);
		}
		close(range_fd);
	}

	/* Read the initial energy baseline; disable RAPL if the read fails. */
	char buf[64];
	ssize_t n = read(rapl_state.rapl_fd, buf, sizeof(buf) - 1);
	if (n <= 0) {
		close(rapl_state.rapl_fd);
		rapl_state.rapl_fd = -1;
		return;
	}
	buf[n] = '\0';
	rapl_state.energy_cur_uj = strtoull(buf, NULL, 10);
	rapl_state.energy_prev_uj = rapl_state.energy_cur_uj;
	rapl_state.time_cur_ms = get_monotonic_ms();
	rapl_state.time_prev_ms = rapl_state.time_cur_ms;
}

/*
 * rapl_sample - Sample RAPL energy and calculate power
 */
static void rapl_sample(void)
{
	/* Invalidate up front; only a clean sample below re-validates. */
	rapl_state.valid = false;

	if (rapl_state.rapl_fd < 0) {
		return;
	}

	/* Read current energy */
	lseek(rapl_state.rapl_fd, 0, SEEK_SET);
	char buf[64];
	ssize_t n = read(rapl_state.rapl_fd, buf, sizeof(buf) - 1);
	if (n <= 0) {
		return;
	}
	buf[n] = '\0';

	rapl_state.energy_prev_uj = rapl_state.energy_cur_uj;
	rapl_state.time_prev_ms = rapl_state.time_cur_ms;

	rapl_state.energy_cur_uj = strtoull(buf, NULL, 10);
	rapl_state.time_cur_ms = get_monotonic_ms();

	/* Calculate power: P = ΔE / Δt, correcting a wrapped energy counter. */
	uint64_t delta_energy_uj = 0;
	if (rapl_state.energy_cur_uj >= rapl_state.energy_prev_uj) {
		delta_energy_uj = rapl_state.energy_cur_uj - rapl_state.energy_prev_uj;
	} else if (rapl_state.energy_max_uj) {
		delta_energy_uj = rapl_state.energy_max_uj - rapl_state.energy_prev_uj + rapl_state.energy_cur_uj;
	} else {
		/* Wrap with unknown range: drop this sample (valid stays false). */
		return;
	}
	uint64_t delta_time_ms = rapl_state.time_cur_ms - rapl_state.time_prev_ms;

	if (delta_time_ms > 0) {
		/* Convert: µJ/ms = µW, then µW → W */
		rapl_state.power_w = (double)delta_energy_uj / (double)delta_time_ms / 1000.0;
		rapl_state.valid = true;
	}
}

/*
 * rapl_close - Clean up RAPL
 */
static void rapl_close(void)
{
	if (rapl_state.rapl_fd >= 0) {
		close(rapl_state.rapl_fd);
		rapl_state.rapl_fd = -1;
	}
}

/*
 * decode_throttle_reasons - Decode GT0_PERF_LIMIT_REASONS bitmask
 *
 * Returns human-readable throttle reason string.
 */
static const char *decode_throttle_reasons(uint32_t reasons)
{
	static char buf[128];
	int n = 0;

	buf[0] = '\0';

	if (reasons == 0) {
		return "NONE";
	}

	/* GT0_PERF_LIMIT_REASONS bits (from xe_gt_throttle_sysfs.c) */
	if (reasons & (1u << 0)) {
		n += snprintf(buf + n, sizeof(buf) - n, "%sPROCHOT", n ? "," : "");
	}
	if (reasons & (1u << 1)) {
		n += snprintf(buf + n, sizeof(buf) - n, "%sTHERMAL", n ? "," : "");
	}
	if (reasons & (1u << 5)) {
		n += snprintf(buf + n, sizeof(buf) - n, "%sRATL", n ? "," : "");
	}
	if (reasons & (1u << 6)) {
		n += snprintf(buf + n, sizeof(buf) - n, "%sVR_THERM", n ? "," : "");
	}
	if (reasons & (1u << 7)) {
		n += snprintf(buf + n, sizeof(buf) - n, "%sVR_TDC", n ? "," : "");
	}
	if (reasons & (1u << 8)) {
		n += snprintf(buf + n, sizeof(buf) - n, "%sPL4", n ? "," : "");
	}
	if (reasons & (1u << 10)) {
		n += snprintf(buf + n, sizeof(buf) - n, "%sPL1", n ? "," : "");
	}
	if (reasons & (1u << 11)) {
		n += snprintf(buf + n, sizeof(buf) - n, "%sPL2", n ? "," : "");
	}
	if (reasons & (1u << 13)) {
		n += snprintf(buf + n, sizeof(buf) - n, "%sINEFFICIENT", n ? "," : "");
	}

	/* Only unhandled bits were set; report the raw mask. */
	if (n == 0) {
		snprintf(buf, sizeof(buf), "0x%08x", reasons);
	}

	return buf;
}

/*
 * read_sysfs_temperature - Read temperature from kernel thermal zones
 *
 * Returns temperature in degrees Celsius, or -1 on error.
 */
static int read_sysfs_temperature(void)
{
	FILE *fp = NULL;
	char path[256], type[64];
	int i = 0;

	/* Try thermal zones 0-9 */
	for (i = 0; i < 10; i++) {
		/* Check zone type */
		snprintf(path, sizeof(path), "/sys/class/thermal/thermal_zone%d/type", i);
		fp = fopen(path, "r");
		if (!fp) {
			continue;
		}

		if (fgets(type, sizeof(type), fp)) {
			/* Remove newline */
			type[strcspn(type, "\n")] = 0;

			/* Look for x86_pkg_temp (package temperature) */
			if (strcmp(type, "x86_pkg_temp") == 0) {
				fclose(fp);

				/* Read temperature (in millidegrees) */
				snprintf(path, sizeof(path), "/sys/class/thermal/thermal_zone%d/temp", i);
				fp = fopen(path, "r");
				if (fp) {
					char tbuf[32];
					if (fgets(tbuf, sizeof(tbuf), fp)) {
						fclose(fp);
						return (int)(strtol(tbuf, NULL, 10) / 1000); /* millidegrees -> °C */
					}
					fclose(fp);
				}
				return -1;
			}
		}
		fclose(fp);
	}

	return -1; /* Not found */
}

static void signal_handler(int sig)
{
	(void)sig;
	running = 0;
}

static void print_usage(const char *prog)
{
	printf("Usage: %s [OPTIONS]\n", prog);
	printf("\nUnified GPU telemetry monitor (PMT + PMU)\n");
	printf("\nOptions:\n");
	printf("  -h, --help     Show this help\n");
	printf("  -j, --json     Output in JSON format\n");
	printf("  -i INTERVAL    Sampling interval in milliseconds (default: 1000)\n");
	printf("  -n COUNT       Number of samples (default: infinite)\n");
	printf("\nExamples:\n");
	printf("  %s              # Monitor continuously\n", prog);
	printf("  %s -i 500 -n 10 # 10 samples at 500ms intervals\n", prog);
	printf("  %s -j > data.json # JSON export\n", prog);
}

/* Dashboard layout helpers - 80 column display */
#define FULL_WIDTH 78
#define COL_WIDTH 38
#define SEP "│"

static void print_header(const char *platform, unsigned short device_id)
{
	printf(COLOR_BOLD);
	printf("+------------------------------------------------------------------------------+\n");
	printf("| iegd %-56s Device: 0x%04x |\n", platform, device_id);
	printf("+------------------------------------------------------------------------------+\n");
	printf(COLOR_RESET);
}

static void print_separator_full(void)
{
	printf("+------------------------------------------------------------------------------+\n");
}

static void print_separator_mid(void)
{
	printf("+======================================+=======================================+\n");
}

static void print_two_col(const char *left, const char *right) { printf("| %-36s | %-37s |\n", left, right); }

/*
 * fmt_cell - "    <label>" left-justified, <value> right-justified to the
 * column's right edge.  Used for every data row so all values in a column
 * share one vertical line (colw = 36 for the left column, 37 for the right).
 */
static void fmt_cell(char *buf, size_t size, int colw, const char *label, const char *value)
{
	int field = colw - 4 - (int)strlen(label); /* width to right-justify value in */

	if (field < (int)strlen(value) + 1) {
		field = (int)strlen(value) + 1; /* never overlap the label */
	}
	snprintf(buf, size, "    %s%*s", label, field, value);
}

static void print_metrics(int sample_num, int interval_ms, struct iegd_telemetry_snapshot_user *snap)
{
	time_t now = time(NULL);
	struct tm tm_info;
	char time_str[32], date_str[32];
	localtime_r(&now, &tm_info);
	strftime(time_str, sizeof(time_str), "%H:%M:%S", &tm_info);
	strftime(date_str, sizeof(date_str), "%Y-%m-%d", &tm_info);

	char lbuf[64], rbuf[64];

	/* Package temperature from sysfs (x86_pkg_temp); no GPU-die sensor */
	int temp_display = read_sysfs_temperature();

	print_separator_mid();

	/* Section 1: GT frequency (driver) and package power/thermal (sysfs) */
	snprintf(lbuf, sizeof(lbuf), "  GT FREQUENCY");
	snprintf(rbuf, sizeof(rbuf), "  PACKAGE POWER & THERMAL");
	print_two_col(lbuf, rbuf);

	char val[48];

	snprintf(val, sizeof(val), "%u MHz", snap->freq_actual_mhz);
	fmt_cell(lbuf, sizeof(lbuf), 36, "Actual Freq:", val);
	if (temp_display >= 0) {
		snprintf(val, sizeof(val), "%d C", temp_display);
	} else {
		snprintf(val, sizeof(val), "(N/A)");
	}
	fmt_cell(rbuf, sizeof(rbuf), 37, "Pkg Temp:", val);
	print_two_col(lbuf, rbuf);

	snprintf(val, sizeof(val), "%u MHz", snap->freq_requested_mhz);
	fmt_cell(lbuf, sizeof(lbuf), 36, "Requested:", val);
	if (rapl_state.valid) {
		snprintf(val, sizeof(val), "%.1f W", rapl_state.power_w);
	} else {
		snprintf(val, sizeof(val), "(N/A)");
	}
	fmt_cell(rbuf, sizeof(rbuf), 37, "Pkg Power:", val);
	print_two_col(lbuf, rbuf);

	snprintf(val, sizeof(val), "%u-%u MHz", snap->freq_min_mhz, snap->freq_max_mhz);
	fmt_cell(lbuf, sizeof(lbuf), 36, "Range (RPn-RP0):", val);
	snprintf(val, sizeof(val), "RC6 %s", snap->gt_cstate == 3 ? "(C6 idle)" : "(C0 active)");
	fmt_cell(rbuf, sizeof(rbuf), 37, "GT State:", val);
	print_two_col(lbuf, rbuf);

	snprintf(val, sizeof(val), "%u MHz (RPa %u)", snap->freq_rpe_mhz, snap->freq_rpa_mhz);
	fmt_cell(lbuf, sizeof(lbuf), 36, "Efficient:", val);
	/* RC6 residency % over this interval, from the monotonic ms counter. */
	{
		static uint64_t prev_rc6_ms;
		static uint64_t prev_ts_ns;
		static bool have_prev;
		uint64_t d_rc6 = snap->rc6_residency_ms - prev_rc6_ms;
		uint64_t d_ns = snap->timestamp_ns - prev_ts_ns;
		double pct = (have_prev && d_ns) ? 100.0 * (double)d_rc6 / ((double)d_ns / 1e6) : 0.0;

		if (pct > 100.0) {
			pct = 100.0;
		}
		if (have_prev) {
			snprintf(val, sizeof(val), "%.1f %%", pct);
		} else {
			snprintf(val, sizeof(val), "(sampling)");
		}
		prev_rc6_ms = snap->rc6_residency_ms;
		prev_ts_ns = snap->timestamp_ns;
		have_prev = true;
	}
	fmt_cell(rbuf, sizeof(rbuf), 37, "RC6 Residency:", val);
	print_two_col(lbuf, rbuf);

	print_separator_mid();

	/* Section 2: GPU utilization (from the same snapshot) */
	snprintf(lbuf, sizeof(lbuf), "  GPU UTILIZATION");
	snprintf(rbuf, sizeof(rbuf), "  ENGINE UTILIZATION");
	print_two_col(lbuf, rbuf);

	snprintf(val, sizeof(val), "%u %%", snap->gpu_busy_pct);
	fmt_cell(lbuf, sizeof(lbuf), 36, "GPU Busy:", val);
	snprintf(val, sizeof(val), "%u %%", snap->engines[IEGD_ENGINE_RENDER].utilization_pct);
	fmt_cell(rbuf, sizeof(rbuf), 37, "RCS0 (Render):", val);
	print_two_col(lbuf, rbuf);

	fmt_cell(lbuf, sizeof(lbuf), 36, "Throttle:", decode_throttle_reasons(snap->throttle_reasons));
	snprintf(val, sizeof(val), "%u %%", snap->engines[IEGD_ENGINE_COPY].utilization_pct);
	fmt_cell(rbuf, sizeof(rbuf), 37, "BCS0 (Blitter):", val);
	print_two_col(lbuf, rbuf);

	print_separator_mid();

	/* Section 3: GPU memory and device info */
	snprintf(lbuf, sizeof(lbuf), "  GPU MEMORY");
	snprintf(rbuf, sizeof(rbuf), "  DEVICE");
	print_two_col(lbuf, rbuf);

	snprintf(val, sizeof(val), "%llu / %llu MB", (unsigned long long)(snap->mem_used_bytes >> 20),
			 (unsigned long long)(snap->mem_total_bytes >> 20));
	fmt_cell(lbuf, sizeof(lbuf), 36, "Used:", val);
	snprintf(val, sizeof(val), "%u.%u.%u", snap->guc_fw_major, snap->guc_fw_minor, snap->guc_fw_patch);
	fmt_cell(rbuf, sizeof(rbuf), 37, "GuC FW:", val);
	print_two_col(lbuf, rbuf);

	snprintf(val, sizeof(val), "%u", snap->reset_count);
	fmt_cell(lbuf, sizeof(lbuf), 36, "GT Resets:", val);
	fmt_cell(rbuf, sizeof(rbuf), 37, "Driver:", snap->driver_version);
	print_two_col(lbuf, rbuf);

	snprintf(val, sizeof(val), "%u EU (%ux%u)", snap->total_eus, snap->num_dss, snap->eus_per_dss);
	fmt_cell(lbuf, sizeof(lbuf), 36, "Topology:", val);
	snprintf(rbuf, sizeof(rbuf), "%*s", COL_WIDTH - 1, "");
	print_two_col(lbuf, rbuf);

	print_separator_full();

	/* Footer — interval reflects the -i argument (default 1000ms). */
	char footer[128], interval_str[16];
	if (interval_ms % 1000 == 0) {
		snprintf(interval_str, sizeof(interval_str), "%ds", interval_ms / 1000);
	} else {
		snprintf(interval_str, sizeof(interval_str), "%dms", interval_ms);
	}
	snprintf(footer, sizeof(footer), "  Updated: %s %s   Interval: %s   Iteration: #%d", date_str, time_str,
			 interval_str, sample_num);
	printf("| %-76s |\n", footer);

	print_separator_full();
}

/*
 * json_escape - Escape a string for inclusion in a JSON string literal.
 *
 * Writes an escaped copy of @src into @dst (bounded by @size), escaping the
 * quote, backslash, and control characters that would otherwise produce
 * invalid JSON.  Fields are NUL-terminated by the kernel but escaped here so
 * unexpected content cannot break downstream parsers.  Returns @dst.
 */
static const char *json_escape(char *dst, size_t size, const char *src)
{
	size_t o = 0;

	for (size_t i = 0; src[i] != '\0' && o + 2 < size; i++) {
		unsigned char c = (unsigned char)src[i];

		if (c == '"' || c == '\\') {
			dst[o++] = '\\';
			dst[o++] = (char)c;
		} else if (c < 0x20) {
			if (o + 6 >= size) {
				break;
			}
			o += (size_t)snprintf(dst + o, size - o, "\\u%04x", c);
		} else {
			dst[o++] = (char)c;
		}
	}
	dst[o] = '\0';
	return dst;
}

static void print_json(int sample_num, struct iegd_telemetry_snapshot_user *snap)
{
	char esc[128];

	if (sample_num > 1) {
		printf(",\n");
	}

	int temp_json = read_sysfs_temperature();

	printf("{\n");
	printf("  \"sample\": %d,\n", sample_num);
	printf("  \"timestamp_ns\": %llu,\n", (unsigned long long)snap->timestamp_ns);
	printf("  \"timestamp_unix\": %lu,\n", (unsigned long)time(NULL));
	printf("  \"platform\": \"%s\",\n", json_escape(esc, sizeof(esc), snap->platform_name));
	printf("  \"vendor_id\": \"0x%04x\",\n", snap->vendor_id);
	printf("  \"device_id\": \"0x%04x\",\n", snap->device_id);
	printf("  \"revision\": %u,\n", snap->revision);
	printf("  \"driver_version\": \"%s\",\n", json_escape(esc, sizeof(esc), snap->driver_version));
	printf("  \"guc_fw_version\": \"%u.%u.%u\",\n", snap->guc_fw_major, snap->guc_fw_minor, snap->guc_fw_patch);
	printf("  \"frequency\": {\n");
	printf("    \"actual_mhz\": %u,\n", snap->freq_actual_mhz);
	printf("    \"requested_mhz\": %u,\n", snap->freq_requested_mhz);
	printf("    \"max_mhz\": %u,\n", snap->freq_max_mhz);
	printf("    \"min_mhz\": %u,\n", snap->freq_min_mhz);
	printf("    \"efficient_mhz\": %u,\n", snap->freq_rpe_mhz);
	printf("    \"rpa_mhz\": %u,\n", snap->freq_rpa_mhz);
	printf("    \"min_operating_mhz\": %u,\n", snap->freq_min_op_mhz);
	printf("    \"max_operating_mhz\": %u\n", snap->freq_max_op_mhz);
	printf("  },\n");
	printf("  \"idle\": {\n");
	printf("    \"rc6_residency_ms\": %llu,\n", (unsigned long long)snap->rc6_residency_ms);
	printf("    \"gt_cstate\": %u,\n", snap->gt_cstate);
	printf("    \"gt_cstate_name\": \"%s\"\n", snap->gt_cstate == 3 ? "C6" : "C0");
	printf("  },\n");
	printf("  \"memory\": {\n");
	printf("    \"used_bytes\": %llu,\n", (unsigned long long)snap->mem_used_bytes);
	printf("    \"total_bytes\": %llu\n", (unsigned long long)snap->mem_total_bytes);
	printf("  },\n");
	printf("  \"reset_count\": %u,\n", snap->reset_count);
	printf("  \"topology\": {\n");
	printf("    \"num_dss\": %u,\n", snap->num_dss);
	printf("    \"eus_per_dss\": %u,\n", snap->eus_per_dss);
	printf("    \"total_eus\": %u\n", snap->total_eus);
	printf("  },\n");
	printf("  \"utilization\": {\n");
	printf("    \"gpu_busy_pct\": %u\n", snap->gpu_busy_pct);
	printf("  },\n");
	printf("  \"throttle\": {\n");
	printf("    \"reasons_hex\": \"0x%08x\",\n", snap->throttle_reasons);
	printf("    \"reasons_decoded\": \"%s\"\n", decode_throttle_reasons(snap->throttle_reasons));
	printf("  },\n");
	printf("  \"package_power\": {\n");
	printf("    \"source\": \"rapl\",\n");
	printf("    \"watts\": %.2f,\n", rapl_state.valid ? rapl_state.power_w : 0.0);
	printf("    \"valid\": %s\n", rapl_state.valid ? "true" : "false");
	printf("  },\n");
	printf("  \"package_temperature\": {\n");
	printf("    \"source\": \"x86_pkg_temp\",\n");
	if (temp_json >= 0) {
		printf("    \"celsius\": %d,\n", temp_json);
	} else {
		printf("    \"celsius\": null,\n");
	}
	printf("    \"valid\": %s\n", temp_json >= 0 ? "true" : "false");
	printf("  }\n");
	printf("}");
	fflush(stdout);
}

int main(int argc, char *argv[])
{
	int fd = -1, ret = 0;
	int interval_ms = 1000;
	int max_samples = 0;
	int sample_count = 0;
	struct iegd_telemetry_snapshot_user snapshot;

	/* Parse arguments */
	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
			print_usage(argv[0]);
			return 0;
		} else if (strcmp(argv[i], "-j") == 0 || strcmp(argv[i], "--json") == 0) {
			json_output = true;
		} else if (strcmp(argv[i], "-i") == 0 && i + 1 < argc) {
			interval_ms = (int)strtol(argv[++i], NULL, 10);
			if (interval_ms < 10) {
				fprintf(stderr, "Error: Interval must be >= 10ms\n");
				return 1;
			}
		} else if (strcmp(argv[i], "-n") == 0 && i + 1 < argc) {
			max_samples = (int)strtol(argv[++i], NULL, 10);
		} else {
			fprintf(stderr, "Error: Unknown option: %s\n", argv[i]);
			print_usage(argv[0]);
			return 1;
		}
	}

	/* Open device */
	fd = open("/dev/iegd", O_RDWR);
	if (fd < 0) {
		fprintf(stderr, "Error: Cannot open /dev/iegd: %s\n", err_str(errno));
		fprintf(stderr, "Make sure driver is loaded: sudo insmod iegd.ko\n");
		return 1;
	}

	/* Setup signal handlers */
	signal(SIGINT, signal_handler);
	signal(SIGTERM, signal_handler);

	/* Initialize RAPL power monitoring */
	rapl_init();

	/* Initialize baseline (first snapshot) */
	memset(&snapshot, 0, sizeof(snapshot));
	if (ioctl(fd, IEGD_IOCTL_GET_TELEMETRY, &snapshot) < 0) {
		fprintf(stderr, "Error: Failed to read telemetry: %s\n", err_str(errno));
		close(fd);
		return 1;
	}
	rapl_sample(); /* Get baseline RAPL reading */
	sleep_ms((unsigned int)interval_ms);

	if (!json_output) {
		print_header(snapshot.platform_name, snapshot.device_id);
	} else {
		printf("[\n");
	}

	/* Main monitoring loop */
	while (running) {
		/* Sample RAPL power */
		rapl_sample();

		memset(&snapshot, 0, sizeof(snapshot));
		ret = ioctl(fd, IEGD_IOCTL_GET_TELEMETRY, &snapshot);
		if (ret < 0) {
			/* Skip the sample so no all-zero snapshot is emitted. */
			fprintf(stderr, "Warning: Failed to read telemetry: %s\n", err_str(errno));
			sleep_ms((unsigned int)interval_ms);
			continue;
		}

		sample_count++;

		if (json_output) {
			print_json(sample_count, &snapshot);
		} else {
			if (sample_count > 1) {
				printf("\033[2J\033[H");
				print_header(snapshot.platform_name, snapshot.device_id);
			}
			print_metrics(sample_count, interval_ms, &snapshot);
		}

		if (max_samples > 0 && sample_count >= max_samples) {
			break;
		}

		sleep_ms((unsigned int)interval_ms);
	}

	if (json_output) {
		printf("\n]\n");
	} else {
		printf("\nMonitoring stopped.\n");
	}

	rapl_close();
	close(fd);
	return 0;
}
