#!/usr/bin/env bash
# Compare native MPEG-4 Part 2 exports in display order with FFmpeg's Xvid IDCT.
set -euo pipefail
cd "$(dirname "$0")/.."
build=$(realpath "${1:-build}")
node=${2:-/dev/dri/renderD128}
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

compare() {
    local input=$1 size=$2 frames output limit=3
    local -a decoder=(-threads 1 -hwaccel none -idct xvid)
    if [[ ${4:-} == cuvid ]]; then
        echo "Checking field prediction against CUVID (exact)"
        decoder=(-hwaccel cuda)
        limit=0
    fi
    echo "$input"
    ffmpeg -nostdin -v error -xerror "${decoder[@]}" -i "$input" -map 0:v:0 \
        -pix_fmt nv12 -fps_mode passthrough -f rawvideo -y "$tmp/ref.nv12"
    # libxvid may delay pictures beyond the encoder frame limit.
    local bytes=$(stat -c %s "$tmp/ref.nv12")
    frames=$((bytes * 2 / (3 * ${size%x*} * ${size#*x})))
    [[ $frames -ge $3 ]]
    output=$(LIBVA_DRIVER_NAME=nvidia LIBVA_DRIVERS_PATH="$build" \
        NV_TEST_DRM="$node" NV_TEST_REFERENCE="$tmp/ref.nv12" NV_TEST_VIDEO="${size}x$frames" \
        NV_TEST_MAX_DELTA="$limit" LD_PRELOAD="$build/libva-mpeg2-egl.so" \
        ffmpeg -nostdin -v error -xerror -filter_threads 1 \
        -init_hw_device "drm=out:$node" -filter_hw_device out \
        -hwaccel vaapi -hwaccel_device "$node" -hwaccel_output_format vaapi \
        -i "$input" -map 0:v:0 -vf hwmap=mode=read,format=drm_prime -fps_mode passthrough \
        -f null - 2>&1) || { echo "$output" >&2; exit 1; }
    echo "$output"
    grep -qx "Matched $frames NV12 frames" <<<"$output"
}

source samples/va/common.sh
source samples/va/mpeg4.sh
