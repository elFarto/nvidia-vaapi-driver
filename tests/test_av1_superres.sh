#!/bin/bash
set -u

# test_av1_superres.sh — AV1 decode with superres.
#
# Superres codes a frame at a reduced width and scales it up after decoding.
# Motion vectors are only projected from references whose coded size matches the
# current frame's (use_ref_frame_mvs), so NVDEC needs the coded width of each
# reference, not the upscaled one.

export LIBVA_DRIVER_NAME=nvidia

TMPDIR=$(mktemp -d)
trap 'rm -rf "$TMPDIR"' EXIT

RENDER_NODE="${RENDER_NODE:-/dev/dri/renderD128}"
LABEL="AV1 with superres matches libdav1d"

result() {
    printf "  %-55s %b\n" "$LABEL" "$1"
    echo ""
    exit "$2"
}

echo ""
echo "=== nvidia-vaapi-driver AV1 superres decode test ==="
echo ""

ffmpeg -hide_banner -loglevel error -f lavfi \
    -i "testsrc2=size=640x360:rate=30:duration=1" \
    -c:v libsvtav1 -preset 8 \
    -svtav1-params "superres-mode=1:superres-denom=12:superres-kf-denom=8" \
    -b:v 400k -g 30 -y "$TMPDIR/in.ivf" 2>/dev/null ||
    result "\033[33mSKIP\033[0m (no libsvtav1 encoder in this ffmpeg)" 77

# Without both tools in the stream the test would pass without exercising anything.
ffmpeg -hide_banner -loglevel trace -i "$TMPDIR/in.ivf" -c:v copy \
    -bsf:v trace_headers -f null - >"$TMPDIR/headers.log" 2>&1
grep -qE ' use_superres .*= 1$' "$TMPDIR/headers.log" &&
    grep -qE ' use_ref_frame_mvs .*= 1$' "$TMPDIR/headers.log" ||
    result "\033[33mSKIP\033[0m (this SVT-AV1 build did not use the needed tools)" 77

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
