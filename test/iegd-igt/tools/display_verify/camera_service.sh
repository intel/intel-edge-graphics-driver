#!/bin/bash
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Intel Corporation
#
# camera_service.sh - capture one frame from a camera on a remote NUC over SSH.
#
# Runs ffmpeg on the NUC to grab a single frame from the V4L2 device and pipes
# the JPEG back over SSH into a local file. No streaming daemon or root required.
#
# The caller supplies the NUC address, SSH user, and password. The camera device
# is optional: if omitted, it is auto-detected on the NUC. If exactly one camera
# is present it is used; if several are present they are all listed and capture
# is declined (pass --camera to choose one) so the caller can verify manually.
# The capture resolution is read from the device at runtime unless CAMERA_RES is
# set.
#
# If a broker is publishing frames to a RAM file on the NUC (this script can
# start one on demand when the device is busy, or one may already be running),
# that file is read instead of opening the device, allowing capture to run
# alongside a live viewer (a V4L2 device is single-consumer). Detection is
# automatic; set CAMERA_SHM= (empty) to always open the device directly.
#
# Missing dependencies (sshpass locally for password auth, ffmpeg on the NUC)
# are installed only when CAMERA_AUTO_INSTALL=1; otherwise the script fails fast
# with a clear message so it never runs apt-get/sudo unexpectedly in a lab/CI box.
#
# Usage: camera_service.sh <out.jpg> [nuc-ip] [device] [resolution]
#
# Config comes from the testbed file (the single source of truth the GIO server
# writes) — see load_testbed() below — then any matching variable already in the
# environment or passed as an argument overrides it. Camera keys in the testbed
# file use the IEGD_CAMERA_* names; this script maps them onto its own CAMERA_*
# variables.
#
# Environment (each overrides the testbed file):
#   CAMERA_NUC_IP       camera host address       (testbed: IEGD_CAMERA_NUC_IP)
#   CAMERA_DEVICE       camera device node        (testbed: IEGD_CAMERA_DEVICE)
#   CAMERA_RES          capture resolution; empty -> read from device at runtime
#   CAMERA_SSH_USER     SSH user (default intel)  (testbed: CAMERA_SSH_USER)
#   CAMERA_SSH_PASS     SSH password; empty -> key auth (testbed: CAMERA_SSH_PASS)
#   CAMERA_FREE_IF_BUSY 1 -> kill any process holding the device
#   CAMERA_AUTO_INSTALL 1 -> auto-install missing sshpass/ffmpeg (default off)
#   CAMERA_SHM          broker RAM file to read; empty -> always use device
#   IEGD_IGT_TESTBED_CONFIG  override the testbed file path (dev/test)
set -euo pipefail

SCRIPT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)

# Load the testbed config the GIO server writes. Publishes a key only when it is
# NOT already set in the environment, so the live environment (GIO/CI/args) wins
# over the file — the same precedence the C test framework uses. Missing file is
# not an error. Path default mirrors iegd_igt_load_testbed(): testbed/testbed.config
# at the iegd-igt root (two levels up from tools/display_verify/).
load_testbed() {
	tb="${IEGD_IGT_TESTBED_CONFIG:-${SCRIPT_DIR}/../../testbed/testbed.config}"
	[ -f "$tb" ] && [ -r "$tb" ] || return 0
	log "loading testbed config: $tb (environment overrides file)"
	while IFS= read -r line || [ -n "$line" ]; do
		line=${line%%$'\r'}
		case "$line" in ''|'#'*) continue ;; esac
		case "$line" in *=*) : ;; *) continue ;; esac
		key=${line%%=*}; val=${line#*=}
		# trim surrounding whitespace on the key
		key=$(printf '%s' "$key" | tr -d '[:space:]')
		# strip surrounding quotes or an unquoted trailing "# comment"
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
	# Map testbed IEGD_CAMERA_* names onto this script's CAMERA_* names (again
	# only if unset, so an explicit CAMERA_* still wins).
	: "${CAMERA_NUC_IP:=${IEGD_CAMERA_NUC_IP:-}}"
	: "${CAMERA_DEVICE:=${IEGD_CAMERA_DEVICE:-}}"
}

log() { echo "[camera_service] $*"; }

# Per-run stderr capture. Created via mktemp (unpredictable name, mode 0600) so a
# hostile symlink cannot be planted at a guessable path and followed by our 2>
# redirects — matters if this ever runs with elevated privileges on a shared box.
# Removed on any exit.
ERRFILE=$(mktemp "${TMPDIR:-/tmp}/camsvc.XXXXXX")
trap 'rm -f "$ERRFILE"' EXIT

# Derive a filesystem-safe token from a camera device node so each camera gets
# its own broker RAM file. This guarantees a broker started for one camera can
# never serve frames when a *different* camera is requested: the frame file is
# keyed to the device, so a mismatch misses and we fall through to opening the
# configured device directly. Keeps capture honest to IEGD_CAMERA_DEVICE.
shm_key() {
	local b
	b=$(basename -- "$1")
	printf '%s' "$b" | tr -c 'A-Za-z0-9._-' '_'
}

# Read the broker RAM file if it holds a frame no older than 5s. Returns 0 and
# writes $OUT on success. A stale file (dead broker) is treated as a miss.
read_broker_frame() {
	local shm="$1"
	[ -n "$shm" ] || return 1
	"${SSH[@]}" "test -f '$shm' && [ \$(( \$(date +%s) - \$(stat -c %Y '$shm') )) -le 5 ]" || return 1
	log "broker live at ${shm}; reading shared frame"
	"${SSH[@]}" "cat '$shm'" > "$OUT" 2>"$ERRFILE" && [ -s "$OUT" ]
}

# Start a detached broker on the NUC that owns the (single-consumer) camera once
# and continuously publishes frames to a RAM file. Test captures then read that
# file, so this coexists with any live viewer and resolves a persistently-busy
# device without us guessing at, or killing, a specific foreign process. Uses
# setsid (not systemd --user) so it survives the SSH session without depending on
# a user D-Bus/linger being present. Returns 0 once a fresh frame is published.
start_remote_broker() {
	local shm="$1"
	local fps="${BROKER_FPS:-10}"

	log "device busy; starting background camera broker on ${NUC_IP} -> ${shm}"
	"${SSH[@]}" "bash -s" <<EOS >/dev/null 2>&1 || true
runner=/tmp/iegd_cam_broker.sh
cat > "\$runner" <<'RUN'
#!/bin/bash
DEV="__DEV__"; SHM="__SHM__"; FPS="__FPS__"; FREE="__FREE__"
while :; do
  # Evict a foreign holder only when the operator opted in (CAMERA_FREE_IF_BUSY).
  # By default we do NOT kill: if the device is genuinely held, ffmpeg below just
  # fails and the broker publishes nothing, so capture fails gracefully instead of
  # disrupting a live viewer — the non-destructive default the caller promises.
  [ "\$FREE" = "1" ] && { fuser -k "\$DEV" 2>/dev/null; sleep 1; }
  ffmpeg -hide_banner -loglevel error -f v4l2 -framerate "\$FPS" -i "\$DEV" \
    -qscale:v 3 -update 1 -y "\$SHM"
  sleep 1
done
RUN
sed -i "s#__DEV__#$DEVICE#g; s#__SHM__#$shm#g; s#__FPS__#$fps#g; s#__FREE__#$FREE_CAMERA#g" "\$runner"
chmod +x "\$runner"
pkill -f "\$runner" 2>/dev/null || true
setsid bash "\$runner" </dev/null >/dev/null 2>&1 &
EOS

	# Wait (up to ~12s) for the broker to claim the device and publish a frame.
	local i
	for i in $(seq 1 12); do
		sleep 1
		if "${SSH[@]}" "test -f '$shm' && [ \$(( \$(date +%s) - \$(stat -c %Y '$shm') )) -le 5 ]"; then
			log "broker publishing frames after ${i}s"
			return 0
		fi
	done
	log "broker did not produce a frame within the timeout"
	return 1
}

load_testbed

OUT="${1:?usage: $0 <out.jpg> [nuc-ip] [device] [resolution]}"
NUC_IP="${2:-${CAMERA_NUC_IP:-}}"
DEVICE="${3:-${CAMERA_DEVICE:-}}"
RES="${4:-${CAMERA_RES:-}}"
SSH_USER="${CAMERA_SSH_USER:-intel}"
# SSH password: from the testbed file / environment. No plaintext default —
# empty means key-based SSH is required.
SSH_PASS="${CAMERA_SSH_PASS:-}"
FREE_CAMERA="${CAMERA_FREE_IF_BUSY:-0}"
# Auto-install missing deps (sshpass locally, ffmpeg on the NUC) is OFF by
# default: in locked-down lab/CI boxes (no sudo, no network, read-only apt) an
# install attempt just wastes time and surprises the operator. Opt in explicitly.
AUTO_INSTALL="${CAMERA_AUTO_INSTALL:-0}"
# Base broker RAM file. Three cases, keyed on whether CAMERA_SHM is set at all
# (existence, not emptiness):
#   unset            -> derive a per-device path below (each camera its own frame)
#   set, non-empty   -> honored verbatim (operator opts into a shared file)
#   set, empty        -> broker disabled: BROKER_SHM empty -> always open the device
# An empty BROKER_SHM makes every "[ -n "$BROKER_SHM" ]" guard below false, so the
# broker read/start paths are skipped and capture goes straight to the device.
if [ -z "${CAMERA_SHM+x}" ]; then
	BROKER_SHM="/dev/shm/iegd_cam_live.jpg"
	CAMERA_SHM_EXPLICIT=0
else
	BROKER_SHM="$CAMERA_SHM"
	CAMERA_SHM_EXPLICIT=1
fi

if [ -z "$NUC_IP" ]; then
	log "no camera NUC address: set IEGD_CAMERA_NUC_IP in the testbed config, export CAMERA_NUC_IP, or pass it as arg 2"
	exit 2
fi

build_ssh_cmd() {
	if [ -n "$SSH_PASS" ]; then
		if ! command -v sshpass >/dev/null && [ "$AUTO_INSTALL" = "1" ]; then
			log "installing sshpass locally (CAMERA_AUTO_INSTALL=1, needed for password auth)..."
			sudo -n apt-get install -y -qq sshpass >/dev/null 2>&1 \
				|| apt-get install -y -qq sshpass >/dev/null 2>&1 || true
		fi
		if ! command -v sshpass >/dev/null; then
			log "ERROR: sshpass unavailable$([ "$AUTO_INSTALL" = "1" ] && printf ' and could not be installed')."
			log "       Set up key-based SSH (ssh-copy-id), install sshpass, or set CAMERA_AUTO_INSTALL=1."
			exit 3
		fi
		export SSHPASS="$SSH_PASS"
		SSH=(sshpass -e ssh -o StrictHostKeyChecking=accept-new
		     -o ConnectTimeout=8 -o PasswordAuthentication=yes "${SSH_USER}@${NUC_IP}")
	else
		SSH=(ssh -o BatchMode=yes -o ConnectTimeout=8 "${SSH_USER}@${NUC_IP}")
	fi
}

build_ssh_cmd
log "connecting to ${SSH_USER}@${NUC_IP}"

# Ensure ffmpeg is present on the NUC.
if ! "${SSH[@]}" 'command -v ffmpeg >/dev/null'; then
	if [ "$AUTO_INSTALL" != "1" ]; then
		log "ERROR: ffmpeg missing on the NUC. Install it there, or set CAMERA_AUTO_INSTALL=1 to auto-install."
		exit 4
	fi
	log "ffmpeg missing on NUC; installing (CAMERA_AUTO_INSTALL=1)..."
	if [ -n "$SSH_PASS" ]; then
		# Feed the sudo password over the SSH stdin channel and have the remote
		# read it into sudo -S, so it is never interpolated into the command line
		# (no leak via the remote process list, and quotes in the password are
		# handled correctly). Best-effort: failure just falls through to the
		# post-check below.
		printf '%s\n' "$SSH_PASS" \
			| "${SSH[@]}" 'sudo -S -p "" apt-get install -y -qq ffmpeg' \
			>/dev/null 2>&1 || true
	else
		"${SSH[@]}" 'sudo -n apt-get install -y -qq ffmpeg' >/dev/null 2>&1 || true
	fi
	if ! "${SSH[@]}" 'command -v ffmpeg >/dev/null'; then
		log "ERROR: ffmpeg unavailable on the NUC and could not be installed."
		exit 4
	fi
fi

# Auto-detect the camera on the NUC when the caller did not specify one, using
# ffmpeg alone (no extra tooling): probe each /dev/video* node with
# -list_formats; capture-capable devices report supported formats, metadata and
# output-only nodes error out and are skipped. Use the sole camera; if several
# exist, list them all and decline capture so the caller verifies manually.
if [ -z "$DEVICE" ]; then
	mapfile -t CAMS < <("${SSH[@]}" 'bash -s' <<'EOS'
for d in /dev/video*; do
	[ -e "$d" ] || continue
	if ffmpeg -hide_banner -f v4l2 -list_formats all -i "$d" 2>&1 \
		| grep -qE 'Raw|Compressed'; then
		echo "$d"
	fi
done
EOS
	)
	case "${#CAMS[@]}" in
	0)
		log "no camera found on ${NUC_IP}"
		exit 4
		;;
	1)
		DEVICE="${CAMS[0]}"
		log "auto-detected camera: ${DEVICE}"
		;;
	*)
		log "multiple cameras found on ${NUC_IP}:"
		for c in "${CAMS[@]}"; do log "    ${c}"; done
		log "cannot auto-select; pass one via --camera. Verify this run manually."
		exit 6
		;;
	esac
fi

# Key the broker RAM file to the resolved device (unless the operator pinned
# CAMERA_SHM explicitly). A DP-camera broker writes iegd_cam_live.<dp>.jpg and
# an HDMI-camera broker writes iegd_cam_live.<hdmi>.jpg, so a request for one
# camera can never be answered with the other camera's frames.
if [ "$CAMERA_SHM_EXPLICIT" -eq 0 ] && [ -n "$BROKER_SHM" ] && [ -n "$DEVICE" ]; then
	BROKER_SHM="${BROKER_SHM%.jpg}.$(shm_key "$DEVICE").jpg"
fi

log "using device=${DEVICE}"
[ -n "$BROKER_SHM" ] && log "broker frame file: ${BROKER_SHM}"

# Read a supported capture resolution at runtime unless overridden, again via
# ffmpeg's -list_formats output (WxH tokens). If none is parsed, ffmpeg
# negotiates the device default at capture time.
if [ -z "$RES" ]; then
	RES=$("${SSH[@]}" "ffmpeg -hide_banner -f v4l2 -list_formats all -i '$DEVICE' 2>&1 \
		| grep -oE '[0-9]+x[0-9]+' | sort -t x -k1,1n | tail -1") || true
	[ -n "$RES" ] && log "device resolution: ${RES}" || log "device resolution: auto (ffmpeg default)"
fi

# Free the camera if requested and it is busy.
if [ "$FREE_CAMERA" = "1" ]; then
	"${SSH[@]}" "dev=\$(readlink -f '$DEVICE'); \
		holder=\$(fuser \"\$dev\" 2>/dev/null | tr -d ' '); \
		[ -n \"\$holder\" ] && { echo '[nuc] freeing camera (pids: '\$holder')'; kill \$holder 2>/dev/null; sleep 1; } || true" \
		2>&1 | sed 's/^/  /' || true
fi

mkdir -p "$(dirname -- "$OUT")"

# Preferred path: read a fresh broker frame from the RAM file (updated within
# the last 5s) so this runs in parallel with a live viewer without opening the
# device. The freshness check avoids serving a stale frame from a dead broker.
if [ -n "$BROKER_SHM" ] && \
	"${SSH[@]}" "test -f '$BROKER_SHM' && [ \$(( \$(date +%s) - \$(stat -c %Y '$BROKER_SHM') )) -le 5 ]"; then
	log "broker live at ${BROKER_SHM}; reading shared frame"
	if "${SSH[@]}" "cat '$BROKER_SHM'" > "$OUT" 2>"$ERRFILE" && [ -s "$OUT" ]; then
		log "captured frame -> ${OUT}"
		exit 0
	fi
	log "broker read failed; falling back to direct device capture"
fi

# Fallback: open the device directly. Only force -video_size when a resolution
# is known; otherwise let ffmpeg negotiate the device's default.
VSIZE=""
[ -n "$RES" ] && VSIZE="-video_size '$RES'"

# A V4L2 device is single-consumer: a previous grab that has not yet released
# the node returns "Device or resource busy". This is typically transient, so
# retry with a short backoff before giving up. Tunables via env:
#   CAMERA_CAPTURE_RETRIES  attempts (default 5)
#   CAMERA_CAPTURE_BACKOFF  seconds between attempts (default 1)
RETRIES="${CAMERA_CAPTURE_RETRIES:-5}"
BACKOFF="${CAMERA_CAPTURE_BACKOFF:-1}"
attempt=1
while :; do
	if "${SSH[@]}" \
		"ffmpeg -hide_banner -loglevel error -f v4l2 $VSIZE -i '$DEVICE' \
		 -frames:v 1 -f image2pipe -vcodec mjpeg pipe:1" > "$OUT" 2>"$ERRFILE"; then
		if [ -s "$OUT" ]; then
			log "captured frame -> ${OUT}${attempt:+ (attempt ${attempt})}"
			exit 0
		fi
	fi

	# Retry only on a transient busy device; other errors fail fast.
	if grep -qiE 'resource busy|Device or resource busy' "$ERRFILE"; then
		if [ "$attempt" -lt "$RETRIES" ]; then
			log "device busy (attempt ${attempt}/${RETRIES}); retrying in ${BACKOFF}s"
			attempt=$((attempt + 1))
			sleep "$BACKOFF"
			continue
		fi
		# Persistently busy: a foreign process owns the single-consumer device
		# and short retries cannot win it. Rather than kill an unknown holder,
		# stand up a broker that owns the device once and publishes frames to a
		# RAM file, then read that file — the non-destructive coexistence path.
		if [ -n "$BROKER_SHM" ] && start_remote_broker "$BROKER_SHM" \
			&& read_broker_frame "$BROKER_SHM"; then
			log "captured frame via broker -> ${OUT}"
			exit 0
		fi
	fi
	break
done

log "capture failed:"
sed 's/^/  /' "$ERRFILE" 2>/dev/null | head -5
exit 5
