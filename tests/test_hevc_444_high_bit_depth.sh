#!/bin/bash
set -u

# test_hevc_444_high_bit_depth.sh — HEVC 4:4:4 at 10 and 12 bits.
#
# FFmpeg picks the closest surface format it can map from those the driver
# offers for the config, and has no mapping for Q416. An 8-bit format offered
# for a 10/12-bit config gets picked, and the decode into it is garbage.
# Whether the hardware decodes or FFmpeg falls back to software, the output
# must match FFmpeg's software decoder.

export LIBVA_DRIVER_NAME=nvidia

TMPDIR=$(mktemp -d)
trap 'rm -rf "$TMPDIR"' EXIT

RENDER_NODE="${RENDER_NODE:-/dev/dri/renderD128}"

result() {
    printf "  %-55s %b\n" "$1" "$2"
    echo ""
    exit "$3"
}

echo ""
echo "=== nvidia-vaapi-driver HEVC 4:4:4 high bit depth decode test ==="
echo ""

passed=0
for depth in 10 12; do
    label="HEVC 4:4:4 ${depth}-bit matches software decode"
    pix_fmt="yuv444p${depth}le"

    ffmpeg -hide_banner -loglevel error -f lavfi \
        -i "testsrc2=size=320x180:rate=30:duration=1" \
        -c:v libx265 -preset ultrafast -x265-params log-level=error \
        -pix_fmt "$pix_fmt" -y "$TMPDIR/in.mp4" 2>/dev/null || {
        printf "  %-55s \033[33mSKIP\033[0m (no ${depth}-bit libx265 encoder in this ffmpeg)\n" "$label"
        continue
    }

    ffmpeg -hide_banner -loglevel error -i "$TMPDIR/in.mp4" \
        -f rawvideo -pix_fmt yuv444p16le -y "$TMPDIR/sw.yuv" 2>/dev/null ||
        result "$label" "\033[31mFAIL\033[0m (software decode failed)" 1

    ffmpeg -hide_banner -loglevel error \
        -hwaccel vaapi -hwaccel_device "$RENDER_NODE" -i "$TMPDIR/in.mp4" \
        -f rawvideo -pix_fmt yuv444p16le -y "$TMPDIR/hw.yuv" 2>"$TMPDIR/hw.log" || {
        cat "$TMPDIR/hw.log"
        result "$label" "\033[31mFAIL\033[0m (decode failed)" 1
    }

    cmp -s "$TMPDIR/hw.yuv" "$TMPDIR/sw.yuv" ||
        result "$label" "\033[31mFAIL\033[0m (output differs from software decode)" 1
    printf "  %-55s \033[32mPASS\033[0m\n" "$label"
    passed=$((passed+1))
done
echo ""
[ "$passed" -gt 0 ] || exit 77
