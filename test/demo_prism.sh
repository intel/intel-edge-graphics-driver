#!/bin/bash
# SPDX-License-Identifier: MIT
# SPDX-FileCopyrightText: Copyright (c) 2026 Intel Corporation
# demo_prism.sh — Demonstrate the IEGD Prism compositor on every monitor
#
# The Prism compositor drives all enabled displays, one thread per monitor.
# This script starts the compositor, reads the per-monitor list (name +
# resolution) from its startup output, and launches a windowed demo layout
# on EACH monitor, with window positions/sizes scaled to that monitor's
# resolution:
#
#   ┌──────────────────────────────────────┐
#   │ TL(render)            TR(render)     │
#   │     ┌────────────────────┐           │
#   │     │  CENTER (render)   │           │
#   │     └────────────────────┘           │
#   │ BL(3d_prim)  BM(3dcube)  BR(bounce) │
#   └──────────────────────────────────────┘

usage() {
    echo "Usage: sudo $0 [WIDTH HEIGHT]"
    echo ""
    echo "Demonstrate the IEGD Prism compositor with multiple windowed clients"
    echo "on every connected monitor."
    echo ""
    echo "Arguments:"
    echo "  WIDTH   Fallback framebuffer width  (default: 1920)"
    echo "  HEIGHT  Fallback framebuffer height (default: 1080)"
    echo "          Only used if monitor auto-detection fails."
    echo "  --help  Show this help message"
    exit 0
}

set -e

# Fallback framebuffer dimensions (used only if monitor detection fails)
FB_W=1920
FB_H=1080

case "${1:-}" in
    --help|-h) usage ;;
esac

if [[ $# -ge 2 ]]; then
    FB_W="$1"
    FB_H="$2"
elif [[ $# -eq 1 ]]; then
    echo "Error: specify both WIDTH and HEIGHT, or neither."
    usage
fi

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
cd "$SCRIPT_DIR"

DELAY=5          # compositor warm-up before reading monitors
LAUNCH_DELAY=2   # delay between launching each client window
RUN_SECONDS=15   # how long to let the full layout run
MARGIN=20

PRISM_LOG="$(mktemp /tmp/iegd_prism_demo.XXXXXX.log)"

PIDS=()

cleanup() {
    echo "Cleaning up..."
    for pid in "${PIDS[@]}"; do
        kill "$pid" 2>/dev/null || true
    done
    wait 2>/dev/null || true
    rm -f "$PRISM_LOG"
    echo "Done."
}
trap cleanup EXIT

# Fisher-Yates shuffle of a named array (in place).
shuffle_array() {
    local -n _arr="$1"
    local i j tmp
    for (( i = ${#_arr[@]} - 1; i > 0; i-- )); do
        j=$(( RANDOM % (i + 1) ))
        tmp="${_arr[i]}"; _arr[i]="${_arr[j]}"; _arr[j]="$tmp"
    done
}

# Launch one client app into a given geometry slot.
# Uses the dynamically-scoped `dopt` array (-d <name>) from the caller.
#   $1 = app key (render|prim|cube|bounce)
#   $2 $3 $4 $5 = x y w h
launch_app() {
    local app="$1" x="$2" y="$3" w="$4" h="$5"
    case "$app" in
        render)
            local r=$(( (RANDOM % 8) + 5 ))   # 5..12 rectangles
            echo "    render_test[${r} rects] ${w}x${h} @ ${x},${y}"
            ./iegd_render_test "${dopt[@]}" "$r" 0 "$x" "$y" "$w" "$h" </dev/null &
            ;;
        prim)
            echo "    3d_primitive ${w}x${h} @ ${x},${y}"
            ./iegd_3d_primitive "${dopt[@]}" "$x" "$y" "$w" "$h" </dev/null &
            ;;
        cube)
            echo "    3dcube ${w}x${h} @ ${x},${y}"
            ./iegd_3dcube "${dopt[@]}" "$x" "$y" "$w" "$h" </dev/null &
            ;;
        bounce)
            local th=$(( (RANDOM % 4) + 3 ))   # 3..6 threads
            local b=$(( (RANDOM % 8) + 6 ))    # 6..13 balls
            echo "    bouncing-ball[${th}t/${b}b] ${w}x${h} @ ${x},${y}"
            ./multi-thread-bouncing-ball-cpu "${dopt[@]}" "$th" "$b" 0 "$x" "$y" "$w" "$h" </dev/null &
            ;;
    esac
    PIDS+=("$!")
}

# Launch the 6-window demo layout on a single monitor, with a randomized
# app-to-slot assignment and launch order so each monitor looks different.
#   $1 = display name (may be empty -> compositor default / monitor 0)
#   $2 = monitor width
#   $3 = monitor height
#   $4 = monitor index (for logging)
launch_for_monitor() {
    local name="$1" W="$2" H="$3" idx="$4"
    local dopt=()
    [[ -n "$name" ]] && dopt=(-d "$name")

    # Window sizes scale with this monitor's dimensions
    local center_w=$(( W * 53 / 100 ))
    local center_h=$(( H * 71 / 100 ))
    local tl_w=$(( W * 42 / 100 ))
    local tl_h=$(( H * 56 / 100 ))
    local small_w=$(( W * 21 / 100 ))
    local small_h=$(( H * 37 / 100 ))

    # Six geometry slots, each "x y w h" (local to this monitor's framebuffer)
    local slots=(
        "$(( (W - center_w) / 2 )) $(( (H - center_h) / 2 )) $center_w $center_h"   # center
        "$MARGIN $MARGIN $tl_w $tl_h"                                               # top-left
        "$(( W - tl_w - MARGIN )) $MARGIN $tl_w $tl_h"                              # top-right
        "$MARGIN $(( H - small_h - MARGIN )) $small_w $small_h"                     # bottom-left
        "$(( (W - small_w) / 2 )) $(( H - small_h - MARGIN )) $small_w $small_h"    # bottom-middle
        "$(( W - small_w - MARGIN )) $(( H - small_h - MARGIN )) $small_w $small_h" # bottom-right
    )

    # Pool of apps to arrange; shuffled so the order/placement differ per monitor
    local apps=(render render render prim cube bounce)
    shuffle_array apps
    shuffle_array slots

    echo "--- Monitor $idx \"${name:-default}\" (${W}x${H}) ---"
    local n=${#slots[@]}
    for (( s = 0; s < n; s++ )); do
        # shellcheck disable=SC2086
        set -- ${slots[$s]}
        launch_app "${apps[$s]}" "$1" "$2" "$3" "$4"
        sleep "$LAUNCH_DELAY"
    done
}

echo "=== IEGD Prism Compositor Multi-Monitor Demo ==="
echo ""

# 1. Launch the Prism compositor (drives all monitors). Capture its output so
#    we can read the per-monitor list it prints during initialization.
echo "[1/3] Starting Prism compositor..."
./iegd_prism </dev/null >"$PRISM_LOG" 2>&1 &
PRISM_PID=$!
PIDS+=("$PRISM_PID")
echo "  PID=$PRISM_PID, log=$PRISM_LOG"
sleep "$DELAY"

if ! kill -0 "$PRISM_PID" 2>/dev/null; then
    echo "Error: Prism compositor exited during startup. Log:"
    cat "$PRISM_LOG"
    exit 1
fi

# 2. Parse the monitor list from the compositor output.
#    Lines look like:
#      ─── Monitor 0: "HDMI-0" (display index 0) ───
#        Resolution: 1920x1080   stride: ...
mapfile -t MON_NAMES < <(grep -oP 'Monitor [0-9]+: "\K[^"]+' "$PRISM_LOG" || true)
mapfile -t MON_RES   < <(grep -oP 'Resolution:\s*\K[0-9]+x[0-9]+' "$PRISM_LOG" || true)

MON_COUNT=${#MON_NAMES[@]}
if [[ "$MON_COUNT" -eq 0 || "${#MON_RES[@]}" -ne "$MON_COUNT" ]]; then
    echo "  Could not auto-detect monitors from compositor output;"
    echo "  falling back to a single default monitor (${FB_W}x${FB_H})."
    MON_NAMES=("")
    MON_RES=("${FB_W}x${FB_H}")
    MON_COUNT=1
fi

echo "[2/3] Detected $MON_COUNT monitor(s):"
for (( m = 0; m < MON_COUNT; m++ )); do
    echo "  [$m] ${MON_NAMES[$m]:-default} -> ${MON_RES[$m]}"
done
echo ""

# 3. Launch the demo layout on each monitor, scaled to its resolution.
echo "[3/3] Launching demo layout on each monitor..."
for (( m = 0; m < MON_COUNT; m++ )); do
    res="${MON_RES[$m]}"
    w="${res%x*}"
    h="${res#*x}"
    launch_for_monitor "${MON_NAMES[$m]}" "$w" "$h" "$m"
done

echo ""
echo "All windows running across $MON_COUNT monitor(s). Running for ${RUN_SECONDS}s..."
sleep "$RUN_SECONDS"

echo ""
echo "=== Demo complete ==="
# cleanup() runs via EXIT trap
