#!/bin/bash
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Intel Corporation
#
# visual_verify.sh - verify a rendered frame on the physical display.
#
# Invoked by a display testcase after it renders a full-screen colour and holds
# it. Captures one frame from a network camera (camera_service.sh), saves it for
# inspection, and classifies its dominant colour against --pattern.
#
# Exit codes:
#   0   PASS  - camera reachable, colour matches
#   1   FAIL  - camera reachable, colour wrong
#   77  SKIP  - no camera, or pattern not colour-keyable; verify manually
#
# Detection classifies the display region's average colour to the nearest
# primary rather than pixel-matching, to tolerate lens skew, glare, and
# auto-exposure.
#
# Usage: visual_verify.sh --testcase NAME --pattern RED [options]
#   --testcase NAME     testcase identifier (required)
#   --pattern PATTERN   expected colour (required). Colour-keyable patterns
#                       (RED|GREEN|BLUE|YELLOW|CYAN|MAGENTA) are auto-verified;
#                       any other value (e.g. WHITE|BLACK) is accepted but
#                       returns SKIP for manual verification.
#   --nuc-ip IP         camera host address
#   --camera DEV        camera device node on the host
#   --ssh-user USER     SSH user for the host
#   --dwell SECONDS     hold before capture (default 1.5)
#   --results-dir DIR   snapshot output directory (default <script>/results)
#
# SSH password is read from CAMERA_SSH_PASS and never passed on the command line.
set -euo pipefail

EXIT_PASS=0
EXIT_FAIL=1
EXIT_SKIP=77

SCRIPT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)

log() { echo "[visual_verify] $*"; }

# Load the testbed config the GIO server writes so bench-specific values (camera
# NUC address, device node, ...) come from the single source of truth rather than
# literals baked into this script. Publishes a key only when it is NOT already set
# in the environment, so the live environment (GIO/CI/args) wins over the file —
# the same precedence the C test framework uses. Missing file is not an error.
# Path mirrors iegd_igt_load_testbed(): testbed/testbed.config at the iegd-igt root
# (two levels up from tools/display_verify/).
load_testbed() {
	tb="${IEGD_IGT_TESTBED_CONFIG:-${SCRIPT_DIR}/../../testbed/testbed.config}"
	[ -f "$tb" ] && [ -r "$tb" ] || return 0
	log "loading testbed config: $tb (environment overrides file)"
	while IFS= read -r line || [ -n "$line" ]; do
		line=${line%%$'\r'}
		case "$line" in ''|'#'*) continue ;; esac
		case "$line" in *=*) : ;; *) continue ;; esac
		key=${line%%=*}; val=${line#*=}
		key=$(printf '%s' "$key" | tr -d '[:space:]')
		val=${val#"${val%%[![:space:]]*}"}          # ltrim
		case "$val" in
			\"*\") val=${val#\"}; val=${val%\"} ;;
			\'*\') val=${val#\'}; val=${val%\'} ;;
			*)     val=${val%%[[:space:]]#*}          # drop " # comment"
			       val=${val%"${val##*[![:space:]]}"} ;; # rtrim
		esac
		# Skip anything that is not a legal shell variable name: an indirect
		# expansion (${!key}) on e.g. "foo-bar" aborts the whole script under
		# set -e, so a stray/typo'd config line must not be fatal. (In a case
		# glob a class is not repeatable, so match the *illegal* shapes: empty,
		# a non-alpha/underscore first char, or any non-word char anywhere.)
		case "$key" in
			'' | [!A-Za-z_]* | *[!A-Za-z0-9_]*) continue ;;
		esac
		# overwrite=0: only set a key the environment/args have not provided.
		# Test for *existence* (${!key+x}), not emptiness — an explicitly-empty
		# override (e.g. CAMERA_SSH_PASS= to force key auth) must win over the file.
		if [ -z "${!key+x}" ]; then
			export "$key=$val"
		fi
	done < "$tb"
}

load_testbed

TESTCASE=""
PATTERN=""
# Bench-specific values: no literal defaults — sourced from the testbed config
# (via load_testbed above) or the environment/args. Unset NUC_IP -> manual_verify()
# SKIPs cleanly instead of burning SSH connect timeouts off-bench. Unset CAMERA ->
# camera_service.sh auto-detects the device on the NUC.
NUC_IP="${IEGD_CAMERA_NUC_IP:-}"
CAMERA="${IEGD_CAMERA_DEVICE:-}"
SSH_USER="${CAMERA_SSH_USER:-intel}"
DWELL="${IEGD_CAMERA_DWELL:-1.5}"
RESULTS_DIR="${IEGD_CAMERA_RESULTS_DIR:-${SCRIPT_DIR}/results}"

# A value-taking flag with no argument would abort on "$2" under set -u; require
# the value explicitly so the missing arg SKIPs with a message instead.
need_val() { [ $# -ge 2 ] || { log "option $1 requires a value"; exit "$EXIT_SKIP"; }; }

while [ $# -gt 0 ]; do
	case "$1" in
	--testcase) need_val "$@"; TESTCASE="$2"; shift 2 ;;
	--pattern) need_val "$@"; PATTERN="$2"; shift 2 ;;
	--nuc-ip) need_val "$@"; NUC_IP="$2"; shift 2 ;;
	--camera) need_val "$@"; CAMERA="$2"; shift 2 ;;
	--ssh-user) need_val "$@"; SSH_USER="$2"; shift 2 ;;
	--dwell) need_val "$@"; DWELL="$2"; shift 2 ;;
	--results-dir) need_val "$@"; RESULTS_DIR="$2"; shift 2 ;;
	--tolerance) need_val "$@"; shift 2 ;; # accepted for parity; detection uses SCREEN_* env
	--port) need_val "$@"; shift 2 ;;      # accepted for parity; unused in this mode
	--capture-only) shift ;;               # accepted for parity; this script never renders
	*) log "unknown option: $1"; exit "$EXIT_SKIP" ;;
	esac
done

[ -n "$TESTCASE" ] || { log "missing --testcase"; exit "$EXIT_SKIP"; }
[ -n "$PATTERN" ] || { log "missing --pattern"; exit "$EXIT_SKIP"; }

SAFE=$(printf '%s' "$TESTCASE" | tr -c 'A-Za-z0-9._-' '_')
SNAP="${RESULTS_DIR}/${SAFE}.jpg"

manual_verify() {
	log "=============================================================="
	log "NO CAMERA AVAILABLE - VERIFY DISPLAY OUTPUT MANUALLY"
	log "expected on screen: full-screen ${PATTERN} frame for ${TESTCASE}"
	log "=============================================================="
	exit "$EXIT_SKIP"
}

[ -n "$NUC_IP" ] || manual_verify

# Hold the pattern on screen so camera exposure settles, then capture one frame.
log "holding pattern for dwell=${DWELL}s"
sleep "$DWELL"

if ! CAMERA_NUC_IP="$NUC_IP" CAMERA_DEVICE="$CAMERA" CAMERA_SSH_USER="$SSH_USER" \
	"$SCRIPT_DIR/camera_service.sh" "$SNAP" "$NUC_IP" "$CAMERA"; then
	log "camera capture failed"
	manual_verify
fi

log "snapshot saved: ${SNAP}"

# Locate the display region and classify its colour. Position is derived from
# the pixels, so a re-aimed camera still works. Prints "OK|FAIL|UNSURE ...".
det=$("$SCRIPT_DIR/screen_detect.sh" "$SNAP" "$PATTERN") || true
verdict=${det%% *}
log "detect: ${det}"

case "$verdict" in
OK)
	log "RESULT: PASS (${TESTCASE}) - ${det#OK }  [snapshot: ${SNAP}]"
	exit "$EXIT_PASS"
	;;
FAIL)
	log "RESULT: FAIL (${TESTCASE}) - ${det#FAIL }  [snapshot: ${SNAP}]"
	exit "$EXIT_FAIL"
	;;
*)
	# UNSURE: pattern not colour-keyable (WHITE/BLACK) or analysis failed.
	# Do not assert a verdict; report expected output for manual confirmation.
	log "=============================================================="
	log "AUTOMATED CHECK NOT RELIABLE FOR ${PATTERN} - VERIFY MANUALLY"
	log "expected on screen: full-screen ${PATTERN} frame for ${TESTCASE}"
	log "confirm from the saved image: ${SNAP}"
	log "=============================================================="
	log "RESULT: SKIP (${TESTCASE})"
	exit "$EXIT_SKIP"
	;;
esac
