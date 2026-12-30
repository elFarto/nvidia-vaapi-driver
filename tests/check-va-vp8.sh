#!/usr/bin/env bash
# Compare native VP8 exports in display order with FFmpeg's libvpx decoder.
set -euo pipefail
cd "$(dirname "$0")/.."
build=$(realpath "${1:-build}")
node=${2:-/dev/dri/renderD128}
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

# VP8 is not available on every NVDEC product (for example Pascal GP106).
probe=$(LIBVA_DRIVER_NAME=nvidia LIBVA_DRIVERS_PATH="$build" \
    ffmpeg -nostdin -v error -filter_threads 1 \
    -init_hw_device "drm=out:$node" -filter_hw_device out \
    -hwaccel vaapi -hwaccel_device "$node" -hwaccel_output_format vaapi \
    -i "$NV_TEST_MEDIA/vp8-ip.ivf" -frames:v 1 -f null - 2>&1) || true
if grep -q "No support for codec vp8 profile" <<<"$probe"; then
    echo "Skipping VP8 fixtures (hardware does not advertise VAProfileVP8Version0_3)" >&2
    exit 77
fi

compare() {
    local input=$1 size=$2 frames=$3 output
    echo "$input"
    output=$(LIBVA_DRIVER_NAME=nvidia LIBVA_DRIVERS_PATH="$build" \
        NV_TEST_DRM="$node" NV_TEST_REFERENCE="$tmp/ref.nv12" NV_TEST_VIDEO="${size}x${frames}" \
        LD_PRELOAD="$build/libva-mpeg2-egl.so" \
        ffmpeg -nostdin -v error -xerror -filter_threads 1 \
        -init_hw_device "drm=out:$node" -filter_hw_device out \
        -hwaccel vaapi -hwaccel_device "$node" -hwaccel_output_format vaapi \
        -i "$input" -map 0:v:0 -vf hwmap=mode=read,format=drm_prime -fps_mode passthrough \
        -f null - 2>&1) || { echo "$output" >&2; exit 1; }
    echo "$output"
    grep -qx "Matched $frames NV12 frames" <<<"$output"
}

verify_stream() {
    local input=$1 size=$2 frames=$3
    ffmpeg -nostdin -v error -xerror -c:v libvpx -i "$input" -map 0:v:0 \
        -pix_fmt nv12 -fps_mode passthrough -f rawvideo -y "$tmp/ref.nv12"
    compare "$input" "$size" "$frames"
}

verify_stream "$NV_TEST_MEDIA/vp8-ip.ivf" 640x360 12

source samples/va/common.sh
source samples/va/vp8.sh

python3 tests/check-va-vp8-recovery.py "$build" "$node" "$tmp/vp8-recovery"
