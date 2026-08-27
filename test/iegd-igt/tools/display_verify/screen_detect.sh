#!/bin/bash
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Intel Corporation
#
# screen_detect.sh - locate the display region in a camera frame and classify
# its colour against an expected pattern.
#
# The screen position is not hardcoded. The frame is downscaled to a coarse grid
# with ffmpeg, then the grid cells matching the expected pattern are found and
# their bounding box and area fraction computed. Those cells are the display,
# wherever the camera is aimed.
#
# Saturated colours are detected reliably: the primaries RED/GREEN/BLUE (one
# channel high, the other two low) and the secondaries YELLOW/CYAN/MAGENTA (two
# channels high, the third low). WHITE and BLACK cannot be keyed on colour
# against a typical room, so they return UNSURE for manual verification rather
# than asserting a verdict.
#
# Tunables (env, all optional):
#   SCREEN_MIN_FRAC   min fraction of frame the screen must fill (default 0.05)
#   SCREEN_GRID_W/H   scan granularity                          (default 32x24)
#   SCREEN_KEY_DELTA  how dominant the pattern channel must be  (default 30)
#   SCREEN_KEY_MIN    min level of the pattern channel          (default 80)
#
# Output (one line on stdout):
#   OK      <PATTERN> <R> <G> <B> <area_frac> <gx0:gy0:gx1:gy1>
#   FAIL    <PATTERN> <R> <G> <B> <area_frac> <box>
#   UNSURE  <PATTERN> [reason]
#
# Exit: 0 verified, 1 mismatch, 77 unreliable/could-not-analyse.
#
# Usage: screen_detect.sh <img.jpg> <PATTERN>
set -euo pipefail

EXIT_PASS=0
EXIT_FAIL=1
EXIT_SKIP=77

IMG="${1:?usage: $0 <img.jpg> <PATTERN>}"
PATTERN=$(printf '%s' "${2:?missing PATTERN}" | tr '[:lower:]' '[:upper:]')

MIN_FRAC="${SCREEN_MIN_FRAC:-0.05}"
GW="${SCREEN_GRID_W:-32}"
GH="${SCREEN_GRID_H:-24}"
DELTA="${SCREEN_KEY_DELTA:-30}"
KEYMIN="${SCREEN_KEY_MIN:-80}"

# Saturated primaries and secondaries are keyable; WHITE/BLACK are not.
case "$PATTERN" in
RED | GREEN | BLUE | YELLOW | CYAN | MAGENTA) ;;
*)
	echo "UNSURE ${PATTERN} not-colour-keyable"
	exit "$EXIT_SKIP"
	;;
esac

# Downscale to a coarse grid and read raw RGB bytes.
bytes=$(ffmpeg -loglevel error -i "$IMG" -vf "scale=${GW}:${GH}" \
	-f rawvideo -pix_fmt rgb24 - 2>/dev/null | od -An -tu1 -v) || {
	echo "UNSURE ${PATTERN} decode-failed"
	exit "$EXIT_SKIP"
}
set -- $bytes

total=$((GW * GH))
minx=$GW; miny=$GH; maxx=-1; maxy=-1; match=0
sumr=0; sumg=0; sumb=0

for ((c = 0; c < total; c++)); do
	r=$1; g=$2; b=$3; shift 3
	x=$((c % GW)); y=$((c / GW))
	hit=0
	# Primaries: the named channel dominates the other two by DELTA.
	# Secondaries: the two named channels are both high (> KEYMIN) and each
	# leads the third (low) channel by DELTA — e.g. YELLOW = high R & G, low B.
	case "$PATTERN" in
	RED)     (( r > KEYMIN && r - g > DELTA && r - b > DELTA )) && hit=1 ;;
	GREEN)   (( g > KEYMIN && g - r > DELTA && g - b > DELTA )) && hit=1 ;;
	BLUE)    (( b > KEYMIN && b - r > DELTA && b - g > DELTA )) && hit=1 ;;
	YELLOW)  (( r > KEYMIN && g > KEYMIN && r - b > DELTA && g - b > DELTA )) && hit=1 ;;
	CYAN)    (( g > KEYMIN && b > KEYMIN && g - r > DELTA && b - r > DELTA )) && hit=1 ;;
	MAGENTA) (( r > KEYMIN && b > KEYMIN && r - g > DELTA && b - g > DELTA )) && hit=1 ;;
	esac
	if [ "$hit" = 1 ]; then
		match=$((match + 1))
		sumr=$((sumr + r)); sumg=$((sumg + g)); sumb=$((sumb + b))
		(( x < minx )) && minx=$x; (( y < miny )) && miny=$y
		(( x > maxx )) && maxx=$x; (( y > maxy )) && maxy=$y
	fi
done

frac=$(awk -v m="$match" -v t="$total" 'BEGIN{printf "%.3f", m/t}')

if [ "$match" -eq 0 ]; then
	echo "FAIL ${PATTERN} 0 0 0 ${frac} none"
	exit "$EXIT_FAIL"
fi

mr=$((sumr / match)); mg=$((sumg / match)); mb=$((sumb / match))
box="${minx}:${miny}:${maxx}:${maxy}"

# Require the matched region to cover a meaningful fraction of the frame.
if [ "$(awk -v f="$frac" -v m="$MIN_FRAC" 'BEGIN{print (f < m) ? 1 : 0}')" = 1 ]; then
	echo "FAIL ${PATTERN} ${mr} ${mg} ${mb} ${frac} ${box}"
	exit "$EXIT_FAIL"
fi

echo "OK ${PATTERN} ${mr} ${mg} ${mb} ${frac} ${box}"
exit "$EXIT_PASS"
