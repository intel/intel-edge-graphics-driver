#!/bin/bash
# SPDX-License-Identifier: MIT
# SPDX-FileCopyrightText: Copyright (c) 2026 Intel Corporation
# demo_prism.sh — Demonstrate the IEGD Prism compositor
#
# Layout (WxH):
#   ┌──────────────────────────────────────┐
#   │ TL(render)            TR(render)     │
#   │     ┌────────────────────┐           │
#   │     │                    │           │
#   │     │  CENTER (render)   │           │
#   │     │                    │           │
#   │     └────────────────────┘           │
#   │ BL(3d_prim)  BM(3dcube)  BR(bounce) │
#   └──────────────────────────────────────┘

usage() {
    echo "Usage: sudo $0 [WIDTH HEIGHT]"
    echo ""
    echo "Demonstrate the IEGD Prism compositor with multiple windowed clients."
    echo ""
    echo "Arguments:"
    echo "  WIDTH   Framebuffer width  (default: 1920)"
    echo "  HEIGHT  Framebuffer height (default: 1080)"
    echo "  --help  Show this help message"
    exit 0
}

set -e

# Parse arguments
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

DELAY=5
MARGIN=20

# Window sizes scale with framebuffer dimensions
CENTER_W=$(( FB_W * 53 / 100 ))   # ~53% of width
CENTER_H=$(( FB_H * 71 / 100 ))   # ~71% of height
TL_W=$(( FB_W * 42 / 100 ))
TL_H=$(( FB_H * 56 / 100 ))
TR_W=$TL_W
TR_H=$TL_H
BL_W=$(( FB_W * 21 / 100 ))
BL_H=$(( FB_H * 37 / 100 ))
BR_W=$BL_W
BR_H=$BL_H
BM_W=$BL_W
BM_H=$BL_H

# Calculate positions
CENTER_X=$(( (FB_W - CENTER_W) / 2 ))
CENTER_Y=$(( (FB_H - CENTER_H) / 2 ))

TL_X=$MARGIN;                        TL_Y=$MARGIN
TR_X=$(( FB_W - TR_W - MARGIN ));    TR_Y=$MARGIN
BL_X=$MARGIN;                        BL_Y=$(( FB_H - BL_H - MARGIN ))
BR_X=$(( FB_W - BR_W - MARGIN ));    BR_Y=$(( FB_H - BR_H - MARGIN ))
BM_X=$(( (FB_W - BM_W) / 2 ));      BM_Y=$(( FB_H - BM_H - MARGIN ))

PIDS=()

cleanup() {
    echo "Cleaning up..."
    for pid in "${PIDS[@]}"; do
        kill "$pid" 2>/dev/null || true
    done
    wait 2>/dev/null
    echo "Done."
}
trap cleanup EXIT

echo "=== IEGD Prism Compositor Demo (${FB_W}x${FB_H}) ==="
echo ""

# 1. Launch Prism compositor
echo "[1/8] Starting Prism compositor..."
./iegd_prism </dev/null &
PRISM_PID=$!
PIDS+=("$PRISM_PID")
echo "  PID=$PRISM_PID"
sleep "$DELAY"

# 2. Launch center render_test (large, 10 rects)
echo "[2/8] Launching center render_test (${CENTER_W}x${CENTER_H} at ${CENTER_X},${CENTER_Y})..."
./iegd_render_test 10 0 "$CENTER_X" "$CENTER_Y" "$CENTER_W" "$CENTER_H" </dev/null &
PID_CENTER=$!
PIDS+=("$PID_CENTER")
echo "  PID=$PID_CENTER"
sleep "$DELAY"

# 3. Launch top-left render_test (small, 5 rects)
echo "[3/8] Launching top-left render_test (${TL_W}x${TL_H} at ${TL_X},${TL_Y})..."
./iegd_render_test 5 0 "$TL_X" "$TL_Y" "$TL_W" "$TL_H" </dev/null &
PID_TL=$!
PIDS+=("$PID_TL")
echo "  PID=$PID_TL"
sleep "$DELAY"

# 4. Launch top-right render_test (small, 5 rects)
echo "[4/8] Launching top-right render_test (${TR_W}x${TR_H} at ${TR_X},${TR_Y})..."
./iegd_render_test 5 0 "$TR_X" "$TR_Y" "$TR_W" "$TR_H" </dev/null &
PID_TR=$!
PIDS+=("$PID_TR")
echo "  PID=$PID_TR"
sleep "$DELAY"

# 5. Launch bottom-left 3d_primitive (small)
echo "[5/8] Launching bottom-left 3d_primitive (${BL_W}x${BL_H} at ${BL_X},${BL_Y})..."
./iegd_3d_primitive "$BL_X" "$BL_Y" "$BL_W" "$BL_H" </dev/null &
PID_BL=$!
PIDS+=("$PID_BL")
echo "  PID=$PID_BL"
sleep "$DELAY"

# 6. Launch bottom-middle 3dcube (small)
echo "[6/8] Launching bottom-middle 3dcube (${BM_W}x${BM_H} at ${BM_X},${BM_Y})..."
./iegd_3dcube "$BM_X" "$BM_Y" "$BM_W" "$BM_H" </dev/null &
PID_BM=$!
PIDS+=("$PID_BM")
echo "  PID=$PID_BM"
sleep "$DELAY"

# 7. Launch bottom-right bouncing-ball (5 threads, 10 balls, no shared color)
echo "[7/8] Launching bottom-right bouncing-ball (${BR_W}x${BR_H} at ${BR_X},${BR_Y})..."
./multi-thread-bouncing-ball-cpu 5 10 0 "$BR_X" "$BR_Y" "$BR_W" "$BR_H" </dev/null &
PID_BR=$!
PIDS+=("$PID_BR")
echo "  PID=$PID_BR"
sleep "$DELAY"

echo ""
echo "[8/8] All 6 windows running.  Letting them run for 10 seconds..."
sleep 10

# Close apps one by one (reverse order)
echo ""
echo "=== Closing windows one by one ==="

echo "Closing bottom-right bouncing-ball (PID=$PID_BR)..."
kill "$PID_BR" 2>/dev/null || true
wait "$PID_BR" 2>/dev/null || true
sleep "$DELAY"

echo "Closing bottom-middle 3dcube (PID=$PID_BM)..."
kill "$PID_BM" 2>/dev/null || true
wait "$PID_BM" 2>/dev/null || true
sleep "$DELAY"

echo "Closing bottom-left 3d_primitive (PID=$PID_BL)..."
kill "$PID_BL" 2>/dev/null || true
wait "$PID_BL" 2>/dev/null || true
sleep "$DELAY"

echo "Closing top-right render_test (PID=$PID_TR)..."
kill "$PID_TR" 2>/dev/null || true
wait "$PID_TR" 2>/dev/null || true
sleep "$DELAY"

echo "Closing top-left render_test (PID=$PID_TL)..."
kill "$PID_TL" 2>/dev/null || true
wait "$PID_TL" 2>/dev/null || true
sleep "$DELAY"

echo "Closing center render_test (PID=$PID_CENTER)..."
kill "$PID_CENTER" 2>/dev/null || true
wait "$PID_CENTER" 2>/dev/null || true
sleep "$DELAY"

echo "Closing Prism compositor (PID=$PRISM_PID)..."
kill "$PRISM_PID" 2>/dev/null || true
wait "$PRISM_PID" 2>/dev/null || true

# Clear the trap since we cleaned up manually
PIDS=()

echo ""
echo "=== Demo complete ==="
