#!/bin/bash
set -u

# test_av1_resize_hang.sh — AV1 decode when the frame size changes between
# frames (reference scaling).
#
# Before changing NVDEC's display area for a new frame size, EndPicture waits
# for the frames already queued to resolve. A client that releases each frame
# as soon as it has read it, as the ffmpeg CLI does, gets the last queued
# surface straight back as the next render target. That reuse must not leave
# EndPicture waiting on the picture it is decoding: a hung decode here also
# ignores SIGTERM.
#
# The decode must also finish bit-exact with libdav1d.

export LIBVA_DRIVER_NAME=nvidia

TMPDIR=$(mktemp -d)
trap 'rm -rf "$TMPDIR"' EXIT

RENDER_NODE="${RENDER_NODE:-/dev/dri/renderD128}"
LABEL="AV1 with reference scaling decodes and matches libdav1d"

result() {
    printf "  %-55s %b\n" "$LABEL" "$1"
    echo ""
    exit "$2"
}

echo ""
echo "=== nvidia-vaapi-driver AV1 resize decode test ==="
echo ""

ffmpeg -hide_banner -loglevel error -f lavfi \
    -i "testsrc2=size=640x360:rate=30:duration=2" \
    -c:v libsvtav1 -preset 10 -g 30 \
    -svtav1-params "resize-mode=1:resize-denom=10:resize-kf-denom=8" \
    -y "$TMPDIR/resize.ivf" 2>/dev/null ||
    result "\033[33mSKIP\033[0m (no libsvtav1 encoder in this ffmpeg)" 77

ffmpeg -hide_banner -loglevel error -c:v libdav1d -i "$TMPDIR/resize.ivf" \
    -noautoscale -f rawvideo -pix_fmt nv12 -y "$TMPDIR/sw.nv12" 2>/dev/null ||
    result "\033[33mSKIP\033[0m (no libdav1d decoder in this ffmpeg)" 77

# Without a size change in the stream the test would pass without exercising anything.
[ "$(ffprobe -v error -c:v libdav1d -show_entries frame=width -of csv=p=0 "$TMPDIR/resize.ivf" | sort -u | wc -l)" -gt 1 ] ||
    result "\033[33mSKIP\033[0m (this SVT-AV1 build did not resize frames)" 77

# SIGTERM does not end a hung decode, so kill it outright.
timeout -s KILL 60 ffmpeg -nostdin -hide_banner -loglevel error \
    -hwaccel vaapi -hwaccel_device "$RENDER_NODE" -i "$TMPDIR/resize.ivf" \
    -noautoscale -f rawvideo -pix_fmt nv12 -y "$TMPDIR/hw.nv12" 2>"$TMPDIR/hw.log"
rc=$?
[ $rc -eq 137 ] && result "\033[31mFAIL\033[0m (decode hung)" 1
[ $rc -ne 0 ] && {
    cat "$TMPDIR/hw.log"
    result "\033[31mFAIL\033[0m (hardware decode failed)" 1
}

if cmp -s "$TMPDIR/hw.nv12" "$TMPDIR/sw.nv12"; then
    result "\033[32mPASS\033[0m (bit-exact)" 0
fi
result "\033[31mFAIL\033[0m (output differs from libdav1d)" 1
