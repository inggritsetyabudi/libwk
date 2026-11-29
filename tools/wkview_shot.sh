#!/bin/bash
# Run wkview under Xvfb and screenshot it (Fase 9 Slice 5).
# Usage: wkview_shot.sh <wk_file> <source_file> <output_png> [width] [height] [frame] [wkview_bin]
#   frame: 0-based frame index for animated files; when given, wkview
#     opens paused at that frame, so the screenshot is deterministic.
#     When omitted, the animation plays from frame 0.
#   wkview_bin: path to the wkview binary (default ./build-viewer/wkview).
# Source may be empty ("") when the .wk file has no source to compare.
WK="$1"; SRC="$2"; OUT="$3"; W="${4:-1280}"; H="${5:-800}"; FRAME="${6:-}"; BIN="${7:-./build-viewer/wkview}"
export DISPLAY=:99
Xvfb :99 -screen 0 ${W}x${H}x24 > /tmp/xvfb.log 2>&1 &
XVFB_PID=$!
sleep 2
if [ -n "$FRAME" ]; then
  "$BIN" --frame "$FRAME" "$WK" "$SRC" > /tmp/wkview.log 2>&1 &
else
  "$BIN" "$WK" "$SRC" > /tmp/wkview.log 2>&1 &
fi
WKVIEW_PID=$!
sleep 4
ffmpeg -y -f x11grab -video_size ${W}x${H} -i :99 -frames:v 1 "$OUT" > /tmp/ffmpeg.log 2>&1
kill $WKVIEW_PID 2>/dev/null
kill $XVFB_PID 2>/dev/null
wait 2>/dev/null
ls -la "$OUT" 2>/dev/null
