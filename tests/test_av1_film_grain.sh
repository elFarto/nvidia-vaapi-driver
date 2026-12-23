#!/bin/bash
set -u

# test_av1_film_grain.sh — AV1 decode with film grain applied.
#
# With apply_grain set, FFmpeg decodes the clean frame into one surface and
# asks for the grain-applied frame in another (current_display_picture), which
# has usually never been a render target. The driver has to give that surface
# a picture index of its own, or the grained frame is never written.
#
# Film grain synthesis is normative, so the hardware decode must be bit-exact
# with libdav1d, which applies grain by default.

export LIBVA_DRIVER_NAME=nvidia

TMPDIR=$(mktemp -d)
trap 'rm -rf "$TMPDIR"' EXIT

RENDER_NODE="${RENDER_NODE:-/dev/dri/renderD128}"
LABEL="AV1 with film grain matches libdav1d"

result() {
    printf "  %-55s %b\n" "$LABEL" "$1"
    echo ""
    exit "$2"
}

echo ""
echo "=== nvidia-vaapi-driver AV1 film grain decode test ==="
echo ""

ffmpeg -hide_banner -loglevel error -f lavfi \
    -i "testsrc2=size=320x180:rate=30:duration=2" \
    -c:v libsvtav1 -preset 10 -svtav1-params "film-grain=8:film-grain-denoise=0" \
    -b:v 300k -g 30 -y "$TMPDIR/grain.ivf" 2>/dev/null ||
    result "\033[33mSKIP\033[0m (no libsvtav1 encoder in this ffmpeg)" 77

# Without grain in the stream the test would pass without exercising anything.
ffmpeg -hide_banner -loglevel trace -i "$TMPDIR/grain.ivf" -c:v copy \
    -bsf:v trace_headers -f null - 2>&1 | grep -qE 'apply_grain .*= 1$' ||
    result "\033[33mSKIP\033[0m (this SVT-AV1 build did not add film grain)" 77

ffmpeg -hide_banner -loglevel error -c:v libdav1d -i "$TMPDIR/grain.ivf" \
    -pix_fmt yuv420p -y "$TMPDIR/sw.yuv" 2>/dev/null ||
    result "\033[33mSKIP\033[0m (no libdav1d decoder in this ffmpeg)" 77

ffmpeg -hide_banner -loglevel error \
    -hwaccel vaapi -hwaccel_device "$RENDER_NODE" \
    -hwaccel_output_format vaapi -i "$TMPDIR/grain.ivf" \
    -vf 'hwdownload,format=nv12' -pix_fmt yuv420p \
    -y "$TMPDIR/hw.yuv" 2>"$TMPDIR/hw.log" || {
    cat "$TMPDIR/hw.log"
    result "\033[31mFAIL\033[0m (hardware decode failed)" 1
}

if cmp -s "$TMPDIR/hw.yuv" "$TMPDIR/sw.yuv"; then
    result "\033[32mPASS\033[0m (bit-exact)" 0
fi
result "\033[31mFAIL\033[0m (output differs from libdav1d)" 1
