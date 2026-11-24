#!/bin/bash
# SPDX-License-Identifier: MIT
# SPDX-FileCopyrightText: Copyright (c) 2026 Intel Corporation

set -eu

SCRIPT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
TEST_LIST_FILE="$SCRIPT_DIR/test-list.txt"
RESULT_ROOT="$SCRIPT_DIR/results"
RESULT_JSON=
INCLUDE_REGEX='.*'
EXCLUDE_REGEX='^$'
# Test suite: full runs all subtests; bat skips the [full-only] entries.
SUITE=full
LIST_ONLY=0
SHOW_TABLE=0
DEVICE_PATH=${IEGD_IGT_DEVICE:-/dev/iegd}
BIN_DIR="$SCRIPT_DIR/build/bin"

# iegd_igt_load_testbed() opens testbed/testbed.config relative to the binary's
# CWD, which is not guaranteed to be this directory (CI runs from the repo root).
# Pin it to the absolute path so IEGD_DISPLAY et al. are always sourced; an
# explicit override in the environment still wins.
export IEGD_IGT_TESTBED_CONFIG="${IEGD_IGT_TESTBED_CONFIG:-$SCRIPT_DIR/testbed/testbed.config}"

# Set to 1 by -k to reload the driver before the test run.
PREPARE_DRIVER=0
# Module name as it appears in /sys/module/.
MODULE_NAME=iegd
# Sysfs path used to check load state without calling lsmod.
SYS_MODULE=/sys/module/$MODULE_NAME

usage() {
	cat <<EOF
Usage: $(basename "$0") [-h] [-l] [-s] [-k] [--suite name] [-t regex] [-x regex] [-d device] [-b bindir] [-o json-file]
  -h           show this help and exit
  -l           list tests and subtests (no run)
  -s           print results as a formatted table after running
  -k           reload driver before running: unload existing iegd, load ../../iegd.ko
               (override path via IEGD_KO_PATH env var)
  --suite <name>
               full (default): run all subtests
               bat: skip the subtests listed under [full-only] in test-list.txt
  -t <regex>   include only matching entries
  -x <regex>   exclude matching entries
  -d <device>  override device path (default: /dev/iegd)
  -b <bindir>  override binary directory (default: build/bin)
  -o <file>    write JSON summary to the given file
EOF
}

# ---------------------------------------------------------------------------
# Driver lifecycle helpers  (-k)
# ---------------------------------------------------------------------------

# Locate iegd.ko without building it.  Resolution order (first match wins):
#   1. IEGD_KO_PATH env variable
#   2. ../../iegd.ko relative to this script (standard IEGD_DEV tree layout)
# Prints the resolved path to stdout; returns 1 if not found.
resolve_ko_path() {
	if [ -n "${IEGD_KO_PATH:-}" ]; then
		if [ ! -f "$IEGD_KO_PATH" ]; then
			printf 'IEGD_KO_PATH="%s" does not exist or is not a regular file\n' "$IEGD_KO_PATH" >&2
			return 1
		fi
		if [ ! -r "$IEGD_KO_PATH" ]; then
			printf 'IEGD_KO_PATH="%s" is not readable\n' "$IEGD_KO_PATH" >&2
			return 1
		fi
		printf '%s' "$IEGD_KO_PATH"
		return 0
	fi
	# Navigate two levels up: test/iegd-igt/ -> test/ -> IEGD_DEV/
	candidate="$SCRIPT_DIR/../../iegd.ko"
	if [ -f "$candidate" ]; then
		printf '%s' "$candidate"
		return 0
	fi
	return 1
}

# Return 0 if iegd is present in /sys/module.
driver_is_loaded() {
	[ -d "$SYS_MODULE" ]
}

# Unload iegd via rmmod and wait up to 2 s for the sysfs entry to clear.
# Fails immediately if rmmod is refused (e.g. open file descriptors hold a ref).
unload_driver() {
	printf '[prepare] Unloading %s... ' "$MODULE_NAME"
	if rmmod "$MODULE_NAME" 2>/dev/null; then
		printf 'done\n'
	else
		printf 'FAILED (rmmod returned non-zero — module may have open references)\n' >&2
		return 1
	fi
	# Poll until /sys/module clears or 2 s elapses (20 × 100 ms).
	i=0
	while [ $i -lt 20 ] && driver_is_loaded; do
		sleep 0.1
		i=$((i + 1))
	done
	if driver_is_loaded; then
		printf '[prepare] ERROR: %s still present in /sys/module after rmmod\n' "$MODULE_NAME" >&2
		return 1
	fi
}

# Load iegd.ko via insmod and wait up to 2 s for /dev/iegd to appear.
# insmod is used instead of modprobe because iegd is a standalone out-of-tree module.
load_driver() {
	ko=$1
	printf '[prepare] Loading %s from %s... ' "$MODULE_NAME" "$ko"
	if insmod "$ko" 2>/dev/null; then
		printf 'done\n'
	else
		printf 'FAILED (insmod returned non-zero — check kernel log for details)\n' >&2
		return 1
	fi
	# udev creates the device node asynchronously; poll until it appears.
	i=0
	while [ $i -lt 20 ] && [ ! -e "$DEVICE_PATH" ]; do
		sleep 0.1
		i=$((i + 1))
	done
	if [ ! -e "$DEVICE_PATH" ]; then
		printf '[prepare] WARNING: %s did not appear within 2 s — udev may be slow\n' "$DEVICE_PATH" >&2
	fi
}

# Unload any running iegd and load the latest .ko before the test suite.
# Requires root (CAP_SYS_MODULE). Sequence: verify root → resolve .ko →
# unload if loaded → insmod → wait for /dev/iegd.
prepare_driver() {
	if [ "$(id -u)" -ne 0 ]; then
		printf '[prepare] ERROR: -k requires root privileges (CAP_SYS_MODULE)\n' >&2
		return 1
	fi

	ko=$(resolve_ko_path) || {
		printf '[prepare] ERROR: iegd.ko not found — set IEGD_KO_PATH or place iegd.ko at ../../iegd.ko\n' >&2
		return 1
	}

	if driver_is_loaded; then
		printf '[prepare] %s currently loaded — unloading before fresh load\n' "$MODULE_NAME"
		unload_driver || return 1
	else
		printf '[prepare] %s not loaded — proceeding to load\n' "$MODULE_NAME"
	fi

	load_driver "$ko" || return 1
	if [ -e "$DEVICE_PATH" ]; then
		printf '[prepare] Driver ready: %s accessible, ko=%s\n' "$DEVICE_PATH" "$(cd "$(dirname "$ko")" && pwd)/$(basename "$ko")"
	else
		printf '[prepare] Driver loaded, but %s is not accessible yet, ko=%s\n' "$DEVICE_PATH" "$(cd "$(dirname "$ko")" && pwd)/$(basename "$ko")" >&2
	fi
}

# Print one test-list.txt section with comments and blank lines removed.
# "" is the leading section (test binaries); "full-only" lists
# binary@subtest entries skipped by the bat suite.
list_section() {
	awk -v want="$1" '
	{ sub(/#.*/, ""); gsub(/^[ \t]+|[ \t\r]+$/, "") }
	$0 == "" { next }
	/^\[.*\]$/ { section = substr($0, 2, length($0) - 2); next }
	section == want { print }
	' "$TEST_LIST_FILE"
}

list_entries() {
	list_section "" | while IFS= read -r test_binary; do
		[ -x "$BIN_DIR/$test_binary" ] || continue
		"$BIN_DIR/$test_binary" --list-subtests | while IFS= read -r subtest_name || [ -n "$subtest_name" ]; do
			[ -n "$subtest_name" ] || continue
			printf '%s@%s\n' "$test_binary" "$subtest_name"
		done
	done
}

# bat suite: drop [full-only] entries (exact match); warn on stale entries.
filter_suite() {
	if [ "$SUITE" != bat ]; then
		cat
		return
	fi
	IEGD_IGT_FULL_ONLY=$(list_section full-only) awk '
	BEGIN {
		n = split(ENVIRON["IEGD_IGT_FULL_ONLY"], entries, "\n")
		for (i = 1; i <= n; i++)
			if (entries[i] != "")
				skip[entries[i]] = 1
	}
	$0 in skip { seen[$0] = 1; next }
	{ print }
	END {
		for (entry in skip)
			if (!(entry in seen))
				printf "WARNING: [full-only] entry matches no subtest: %s\n", entry > "/dev/stderr"
	}
	'
}

selected_entries() {
	list_entries \
		| filter_suite \
		| { grep -E -- "$INCLUDE_REGEX" || true; } \
		| { grep -Ev -- "$EXCLUDE_REGEX" || true; }
}

print_table() {
	json_file=$1
	awk '
	BEGIN { i=0; reason="-" }
	/"device"/          { gsub(/.*"device": *"|",?$/, ""); device=$0 }
	/"total": *[0-9]/   { gsub(/.*"total": *|,?$/, "");    total=$0 }
	/"pass": *[0-9]/    { gsub(/.*"pass": *|,?$/, "");     pass=$0 }
	/"fail": *[0-9]/    { gsub(/.*"fail": *|,?$/, "");     fail=$0 }
	/"skip": *[0-9]/    { gsub(/.*"skip": *|,?$/, "");     skip=$0 }
	/"binary"/    { gsub(/.*"binary": *"|",?$/, ""); binary=$0 }
	/"subtest"/   { gsub(/.*"subtest": *"|",?$/, ""); subtest=$0 }
	/"status"/ && binary != "" {
		gsub(/.*"status": *"|",?$/, ""); status=$0
		if (status == "success") icon="PASS"
		else if (status == "skip")    icon="SKIP"
		else                          icon="FAIL"
	}
	/"reason"/    { gsub(/.*"reason": *"|",?$/, ""); reason=$0; if (reason=="") reason="-" }
	/"elapsed_ms"/ {
		gsub(/.*"elapsed_ms": *|,?$/, ""); ms=$0
		rows[++i] = sprintf("%-4d %-42s %-22s %-8s %-22s %.3fs", i, binary, subtest, icon, reason, ms/1000)
		binary=""; reason="-"
	}
	END {
		printf "Device : %s\n", device
		printf "Total  : %s  |  Pass: %s  |  Skip: %s  |  Fail: %s\n\n", total, pass, skip, fail
		printf "%-4s %-42s %-22s %-8s %-22s %s\n", "#", "Test", "Subtest", "Status", "Reason", "Time"
		print "-------------------------------------------------------------------------------------------------------------------"
		for (j=1; j<=i; j++) print rows[j]
	}
	' "$json_file"
}

escape_html() {
	printf '%s' "$1" | sed 's/&/\&amp;/g; s/</\&lt;/g; s/>/\&gt;/g; s/"/\&quot;/g'
}

escape_json() {
	printf '%s' "$1" | sed 's/\\/\\\\/g; s/"/\\"/g; s/	/\\t/g' | tr -d '\n\r'
}

gen_html() {
	json_file=$1
	html_file=$2
	result_dir=$(CDPATH= cd -- "$(dirname -- "$json_file")" && pwd)

	# parse summary fields
	device=$(awk '/"device"/ { gsub(/.*"device": *"|",?$/, ""); print; exit }' "$json_file")
	timestamp=$(awk '/"timestamp"/ { gsub(/.*"timestamp": *"|",?$/, ""); print; exit }' "$json_file")
	total=$(awk '/"total"/ { gsub(/.*"total": *|,?$/, ""); print; exit }' "$json_file")
	pass=$(awk '/"pass"/ { gsub(/.*"pass": *|,?$/, ""); print; exit }' "$json_file")
	fail=$(awk '/"fail"/ { gsub(/.*"fail": *|,?$/, ""); print; exit }' "$json_file")
	skip=$(awk '/"skip"/ { gsub(/.*"skip": *|,?$/, ""); print; exit }' "$json_file")

	pct() { [ "$total" -gt 0 ] && awk "BEGIN{printf \"%.1f%%\", $1*100/$total}" || printf '0%%'; }

	{
		cat <<HTML
<!DOCTYPE html>
<html lang="en">
<head>
  <meta charset="UTF-8">
  <title>IEGD-IGT Report &mdash; $(escape_html "$timestamp")</title>
  <style>
    body{font-family:Arial,sans-serif;margin:32px;background:#f5f5f5;color:#212121}
    h1{font-size:1.4em;margin-bottom:4px}.ts{color:#666;font-size:.9em;margin-bottom:24px}
    .cards{display:flex;gap:16px;margin-bottom:28px;flex-wrap:wrap}
    .card{background:#fff;border-radius:8px;padding:16px 24px;min-width:120px;box-shadow:0 1px 4px rgba(0,0,0,.12);text-align:center}
    .card .num{font-size:2em;font-weight:bold}.card .lbl{font-size:.8em;color:#666;margin-top:2px}
    .card .pct{font-size:.85em;color:#999}
    .pass{color:#2e7d32}.fail{color:#c62828}.skip{color:#e65100}.total{color:#1565c0}
    table{border-collapse:collapse;width:100%;background:#fff;border-radius:8px;overflow:hidden;box-shadow:0 1px 4px rgba(0,0,0,.12)}
    th{background:#1565c0;color:#fff;padding:10px 12px;text-align:left;font-size:.85em}
    td{padding:9px 12px;border-bottom:1px solid #eee;font-size:.88em;vertical-align:top}
    tr:last-child td{border-bottom:none}tr:hover td{background:#f0f4ff}
    pre.log{background:#1e1e1e;color:#d4d4d4;padding:12px;border-radius:4px;font-size:.78em;overflow-x:auto;margin-top:8px;white-space:pre-wrap}
    summary{cursor:pointer;color:#1565c0}
    .device{background:#fff;border-radius:8px;padding:10px 16px;display:inline-block;margin-bottom:20px;box-shadow:0 1px 4px rgba(0,0,0,.1);font-size:.9em}
  </style>
</head>
<body>
  <h1>IEGD-IGT Test Report</h1>
  <div class="ts">Run: $(escape_html "$timestamp")</div>
  <div class="device">Device: <strong>$(escape_html "$device")</strong></div>
  <div class="cards">
    <div class="card"><div class="num total">$total</div><div class="lbl">Total</div></div>
    <div class="card"><div class="num pass">$pass</div><div class="lbl">Pass</div><div class="pct">$(pct "$pass")</div></div>
    <div class="card"><div class="num fail">$fail</div><div class="lbl">Fail</div><div class="pct">$(pct "$fail")</div></div>
    <div class="card"><div class="num skip">$skip</div><div class="lbl">Skip</div><div class="pct">$(pct "$skip")</div></div>
  </div>
  <table>
    <thead><tr><th>#</th><th>Test</th><th>Subtest</th><th>Status</th><th>Reason</th><th>Time</th><th>Log</th></tr></thead>
    <tbody>
HTML

		# emit one complete table row per result entry, with log content inline
		awk -v OFS='\t' '
		/"binary"/  { gsub(/.*"binary": *"|",?$/, "");  binary=$0 }
		/"subtest"/ { gsub(/.*"subtest": *"|",?$/, ""); subtest=$0 }
		/"status"/ && binary != "" {
			gsub(/.*"status": *"|",?$/, ""); status=$0
			if (status=="success") { color="#2e7d32"; label="PASS" }
			else if (status=="skip") { color="#e65100"; label="SKIP" }
			else { color="#c62828"; label="FAIL" }
		}
		/"reason"/ { gsub(/.*"reason": *"|",?$/, ""); reason=$0; if (reason=="") reason="-" }
		/"elapsed_ms"/ {
			gsub(/.*"elapsed_ms": *|,?$/, ""); ms=$0
			elapsed = sprintf("%.3fs", ms/1000)
		}
		/"log"/ {
			gsub(/.*"log": *"|",?$/, ""); log_rel=$0
			print ++i, binary, subtest, color, label, reason, elapsed, log_rel
			binary=""; reason="-"
		}
		' "$json_file" | while IFS="$(printf '\t')" read -r rownum binary subtest color label reason elapsed log_rel; do
			log_path="$result_dir/$log_rel"
			log_name=$(basename "$log_rel")
			if [ -f "$log_path" ]; then
				log_content=$(escape_html "$(cat "$log_path")")
			else
				log_content="(log not found)"
			fi
			printf '      <tr><td>%s</td><td>%s</td><td>%s</td><td><span style="color:%s;font-weight:bold">%s</span></td><td>%s</td><td>%s</td><td><details><summary><a href="%s">%s</a></summary><pre class="log">%s</pre></details></td></tr>\n' \
				"$rownum" \
				"$(escape_html "$binary")" \
				"$(escape_html "$subtest")" \
				"$color" "$label" \
				"$(escape_html "$reason")" \
				"$elapsed" \
				"$(escape_html "$log_rel")" \
				"$(escape_html "$log_name")" \
				"$log_content"
		done

		cat <<HTML
    </tbody>
  </table>
</body>
</html>
HTML
	} > "$html_file"
}

run_selected() {
	if [ ! -f "$TEST_LIST_FILE" ]; then
		printf 'ERROR: test list not found: %s\n' "$TEST_LIST_FILE" >&2
		return 1
	fi

	timestamp=$(date +%Y%m%d-%H%M%S)
	if [ -n "$RESULT_JSON" ]; then
		result_dir=$(CDPATH= cd -- "$(dirname -- "$RESULT_JSON")" && pwd)
		json_file=$RESULT_JSON
	else
		result_dir="$RESULT_ROOT/$timestamp"
		json_file="$result_dir/results.json"
	fi
	log_dir="$result_dir/logs"
	entries_file="$result_dir/selected-tests.txt"
	count=0
	success_count=0
	fail_count=0
	skip_count=0

	mkdir -p "$log_dir"
	selected_entries > "$entries_file"

	if [ ! -s "$entries_file" ]; then
		printf 'ERROR: no tests selected (check -t/-x filters and test-list.txt)\n' >&2
		return 1
	fi

	results_tmp=$(mktemp)
	trap 'rm -f "$results_tmp"' EXIT INT TERM

	while IFS= read -r entry; do
		[ -n "$entry" ] || continue
		test_binary=${entry%@*}
		subtest_name=${entry#*@}
		case "$test_binary" in
			*/*) printf 'ERROR: invalid test binary name (path traversal): %s\n' "$test_binary" >&2; return 1;;
		esac
		log_file="$log_dir/${test_binary}@${subtest_name}.log"

		printf 'Running %s\n' "$entry"
		start_ts=$("$BIN_DIR/iegd_igt_gettime" 2>/dev/null) || start_ts=0
		set +e
		# Detach the child's stdin from this loop's input. A test's visual-verify
		# path shells out to ssh (camera_service.sh), and ssh reads stdin — which
		# would otherwise be the entries file this loop is iterating, draining the
		# remaining entries and cutting the run short. </dev/null keeps the loop's
		# stdin to itself.
		IEGD_IGT_DEVICE="$DEVICE_PATH" "$BIN_DIR/$test_binary" --run-subtest "$subtest_name" > "$log_file" 2>&1 < /dev/null
		exit_code=$?
		set -e
		end_ts=$("$BIN_DIR/iegd_igt_gettime" 2>/dev/null) || end_ts=$start_ts
		elapsed_ms=$(awk "BEGIN{d=$end_ts-$start_ts; print (d<0)?0:int(d)}")

		status=fail
		if [ "$exit_code" -eq 0 ]; then
			status=success
			success_count=$((success_count + 1))
		elif [ "$exit_code" -eq 77 ]; then
			status=skip
			skip_count=$((skip_count + 1))
		else
			fail_count=$((fail_count + 1))
		fi

		# Sub-reason: the last "reason=<CODE>" a SKIP/FAIL emitted into the log.
		# Empty for a plain pass or an untagged skip/fail.
		reason=$(sed -n 's/.*reason=\([A-Z0-9_]*\).*/\1/p' "$log_file" | tail -n1)

		count=$((count + 1))

		log_rel="logs/${test_binary}@${subtest_name}.log"
		# Append result object to a temp file with real newlines (avoids \n-in-string issues)
		{
			[ "$count" -gt 1 ] && printf ',\n'
			printf '    {\n'
			printf '      "name": "%s",\n'    "$(escape_json "$entry")"
			printf '      "binary": "%s",\n'  "$(escape_json "$test_binary")"
			printf '      "subtest": "%s",\n' "$(escape_json "$subtest_name")"
			printf '      "status": "%s",\n'  "$status"
			printf '      "reason": "%s",\n'  "$(escape_json "$reason")"
			printf '      "exit_code": %d,\n' "$exit_code"
			printf '      "elapsed_ms": %d,\n' "$elapsed_ms"
			printf '      "log": "%s"\n'      "$(escape_json "$log_rel")"
			printf '    }'
		} >> "$results_tmp"
	done < "$entries_file"

	mkdir -p "$(dirname "$json_file")"
	# write JSON with summary block, then inline the pre-built results
	{
		printf '{\n'
		printf '  "summary": {\n'
		printf '    "timestamp": "%s",\n' "$(escape_json "$timestamp")"
		printf '    "device": "%s",\n' "$(escape_json "$DEVICE_PATH")"
		printf '    "total": %d,\n' "$count"
		printf '    "pass": %d,\n' "$success_count"
		printf '    "fail": %d,\n' "$fail_count"
		printf '    "skip": %d\n' "$skip_count"
		printf '  },\n'
		printf '  "results": [\n'
		cat "$results_tmp"
		printf '\n  ]\n'
		printf '}\n'
	} > "$json_file"
	rm -f "$results_tmp"

	printf 'Results written to %s\n' "$json_file"
	printf 'Summary: total=%d success=%d skip=%d fail=%d\n' "$count" "$success_count" "$skip_count" "$fail_count"

	html_file="$(dirname "$json_file")/report.html"
	gen_html "$json_file" "$html_file"
	printf 'HTML report: %s\n' "$html_file"

	if [ "$fail_count" -ne 0 ]; then
		return 1
	fi

	if [ "$skip_count" -ne 0 ] && [ "$success_count" -eq 0 ]; then
		return 77
	fi

	return 0
}

# getopts has no long options: extract --suite, keep the rest for getopts.
# Values of -t/-x/-d/-b/-o and arguments after "--" are passed through as-is.
suite_arg_pending=0
value_pending=0
end_of_opts=0
for arg do
	shift
	if [ "$suite_arg_pending" -eq 1 ]; then
		SUITE=$arg
		suite_arg_pending=0
		continue
	fi
	if [ "$value_pending" -eq 1 ] || [ "$end_of_opts" -eq 1 ]; then
		value_pending=0
		set -- "$@" "$arg"
		continue
	fi
	case "$arg" in
		--suite) suite_arg_pending=1 ;;
		--suite=*) SUITE=${arg#--suite=} ;;
		--)
			end_of_opts=1
			set -- "$@" "$arg"
			;;
		--*) set -- "$@" "$arg" ;;
		-?*)
			set -- "$@" "$arg"
			# In a flag cluster, an option taking a value consumes the rest of
			# the word, or the next argument if it is last.
			flags=${arg#-}
			while [ -n "$flags" ]; do
				rest=${flags#?}
				case "${flags%"$rest"}" in
					[txdbo])
						[ -z "$rest" ] && value_pending=1
						break
						;;
				esac
				flags=$rest
			done
			;;
		*) set -- "$@" "$arg" ;;
	esac
done
if [ "$suite_arg_pending" -eq 1 ]; then
	printf 'ERROR: --suite requires an argument (full or bat)\n' >&2
	usage >&2
	exit 2
fi
case "$SUITE" in
	full|bat) ;;
	*)
		printf 'ERROR: unknown suite: %s (expected full or bat)\n' "$SUITE" >&2
		usage >&2
		exit 2
		;;
esac

while getopts 'hlskt:x:d:b:o:' opt; do
	case "$opt" in
		h)
			usage
			exit 0
			;;
		l)
			LIST_ONLY=1
			;;
		s)
			SHOW_TABLE=1
			;;
		k)
			PREPARE_DRIVER=1
			;;
		t)
			INCLUDE_REGEX=$OPTARG
			;;
		x)
			EXCLUDE_REGEX=$OPTARG
			;;
		d)
			DEVICE_PATH=$OPTARG
			;;
		b)
			case "$OPTARG" in
				/*) BIN_DIR=$OPTARG ;;
				*)  BIN_DIR="$SCRIPT_DIR/$OPTARG" ;;
			esac
			;;
		o)
			RESULT_JSON=$OPTARG
			;;
		*)
			usage
			exit 2
			;;
	esac
done

if [ "$LIST_ONLY" -eq 1 ]; then
	selected_entries
	exit 0
fi

if [ "$PREPARE_DRIVER" -eq 1 ]; then
	prepare_driver || exit 1
fi

run_rc=0; run_selected || run_rc=$?

if [ "$SHOW_TABLE" -eq 1 ]; then
	if [ -n "$RESULT_JSON" ] && [ -f "$RESULT_JSON" ]; then
		latest_json="$RESULT_JSON"
	else
		latest_json=$(find "$RESULT_ROOT" -name 'results.json' -type f 2>/dev/null | sort | tail -1)
	fi
	if [ -n "$latest_json" ] && [ -f "$latest_json" ]; then
		summary_file="$(dirname "$latest_json")/summary.txt"
		print_table "$latest_json" | tee "$summary_file"
		printf 'Table saved to %s\n' "$summary_file"
	fi
fi

exit $run_rc