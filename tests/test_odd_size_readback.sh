#!/bin/bash
set -u

# test_odd_size_readback.sh — reading back frames with an odd width or height.
#
# The chroma planes of an odd-sized 4:2:0 image round up. With a chroma pitch
# that is too small FFmpeg aborts, and with too few chroma rows the last one is
# never written.
#
# The clips are error resilient so that every VP9 frame header carries the full
# loop filter state, which keeps the test independent of how the driver tracks
# that state between frames.

export LIBVA_DRIVER_NAME=nvidia

TMPDIR=$(mktemp -d)
trap 'rm -rf "$TMPDIR"' EXIT
ulimit -c 0

RENDER_NODE="${RENDER_NODE:-/dev/dri/renderD128}"
FAILED=0

result() {
    printf "  %-55s %b\n" "$1" "$2"
}

echo ""
echo "=== nvidia-vaapi-driver odd-sized readback test ==="
echo ""

for size in 320x180 427x240 320x181 427x241; do
    label="VP9 $size matches software decode"
    clip="$TMPDIR/$size.webm"

    # testsrc2 only makes even sizes, and 4:2:0 can only be cropped to even ones.
    ffmpeg -hide_banner -loglevel error -f lavfi \
        -i "testsrc2=size=640x360:rate=30:duration=1" \
        -vf "format=yuv444p,crop=${size/x/:}:0:0,format=yuv420p" \
        -c:v libvpx-vp9 -deadline realtime -cpu-used 8 -error-resilient 1 \
        -b:v 1M -y "$clip" 2>/dev/null || {
        result "$label" "\033[33mSKIP\033[0m (no libvpx-vp9 encoder in this ffmpeg)"
        exit 77
    }

    ffmpeg -hide_banner -loglevel error -i "$clip" -pix_fmt nv12 \
        -f rawvideo -y "$TMPDIR/sw.yuv" || exit 1

    if ! ffmpeg -hide_banner -loglevel error \
        -hwaccel vaapi -hwaccel_device "$RENDER_NODE" \
        -hwaccel_output_format vaapi -i "$clip" \
        -vf 'hwdownload,format=nv12' -f rawvideo \
        -y "$TMPDIR/hw.yuv" 2>"$TMPDIR/hw.log"; then
        cat "$TMPDIR/hw.log"
        result "$label" "\033[31mFAIL\033[0m (hardware decode failed)"
        FAILED=1
    elif cmp -s "$TMPDIR/hw.yuv" "$TMPDIR/sw.yuv"; then
        result "$label" "\033[32mPASS\033[0m (bit-exact)"
    else
        result "$label" "\033[31mFAIL\033[0m (output differs from software decode)"
        FAILED=1
    fi
done

echo ""
exit "$FAILED"
