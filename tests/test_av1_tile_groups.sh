#!/bin/bash
set -u

# test_av1_tile_groups.sh — AV1 frames split into several tile groups.
#
# FFmpeg submits a slice parameter buffer and a slice data buffer for each tile
# group. The offsets of the second and later groups are relative to their own
# data, not to the start of the frame.

export LIBVA_DRIVER_NAME=nvidia

TMPDIR=$(mktemp -d)
trap 'rm -rf "$TMPDIR"' EXIT

RENDER_NODE="${RENDER_NODE:-/dev/dri/renderD128}"
LABEL="AV1 with several tile groups matches libdav1d"

result() {
    printf "  %-55s %b\n" "$LABEL" "$1"
    echo ""
    exit "$2"
}

echo ""
echo "=== nvidia-vaapi-driver AV1 tile group decode test ==="
echo ""

ffmpeg -hide_banner -loglevel error -f lavfi \
    -i "testsrc2=size=1280x720:rate=30:duration=1" \
    -c:v libaom-av1 -usage realtime -cpu-used 8 \
    -tile-columns 2 -tile-rows 1 -aom-params num-tile-groups=4 \
    -b:v 1M -y "$TMPDIR/in.ivf" 2>/dev/null ||
    result "\033[33mSKIP\033[0m (no libaom-av1 encoder in this ffmpeg)" 77

# With one tile group per frame the test would pass without exercising anything.
ffmpeg -hide_banner -loglevel trace -i "$TMPDIR/in.ivf" -c:v copy \
    -bsf:v trace_headers -f null - 2>&1 |
    grep -qE 'tile_start_and_end_present_flag .*= 1$' ||
    result "\033[33mSKIP\033[0m (this libaom build wrote one tile group per frame)" 77

ffmpeg -hide_banner -loglevel error -c:v libdav1d -i "$TMPDIR/in.ivf" \
    -pix_fmt yuv420p -y "$TMPDIR/sw.yuv" 2>/dev/null ||
    result "\033[33mSKIP\033[0m (no libdav1d decoder in this ffmpeg)" 77

ffmpeg -hide_banner -loglevel error \
    -hwaccel vaapi -hwaccel_device "$RENDER_NODE" \
    -hwaccel_output_format vaapi -i "$TMPDIR/in.ivf" \
    -vf 'hwdownload,format=nv12' -pix_fmt yuv420p \
    -y "$TMPDIR/hw.yuv" 2>"$TMPDIR/hw.log" || {
    cat "$TMPDIR/hw.log"
    result "\033[31mFAIL\033[0m (hardware decode failed)" 1
}

if cmp -s "$TMPDIR/hw.yuv" "$TMPDIR/sw.yuv"; then
    result "\033[32mPASS\033[0m (bit-exact)" 0
fi
result "\033[31mFAIL\033[0m (output differs from libdav1d)" 1
