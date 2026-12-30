#!/usr/bin/env bash
# Compare native HEVC exports in display order with FFmpeg's software decoder.
set -euo pipefail
cd "$(dirname "$0")/.."
build=$(realpath "${1:-build}")
node=${2:-/dev/dri/renderD128}
samples=${3:-${VA_SAMPLE_CACHE:-$build}/hevc-samples}
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

compare() {
    local input=$1 size=$2 frames=$3 format=${4:-nv12} reference_mode=${5:-} output
    local reference_pix_fmt nv_test_format
    local -a reference_options=()
    if [[ $reference_mode == uncropped ]]; then
        reference_options=(-apply_cropping 0)
    fi
    case $format in
        nv12) reference_pix_fmt=nv12; nv_test_format=nv12 ;;
        p010) reference_pix_fmt=p010le; nv_test_format=p010 ;;
        p012) reference_pix_fmt=p012le; nv_test_format=p012 ;;
        p208) reference_pix_fmt=nv16; nv_test_format=p208 ;;
        p210) reference_pix_fmt=p210le; nv_test_format=p210 ;;
        p212) reference_pix_fmt=p212le; nv_test_format=p212 ;;
        444p) reference_pix_fmt=yuv444p; nv_test_format=444p ;;
        q416-10) reference_pix_fmt=yuv444p10msble; nv_test_format=q416-10 ;;
        q416-12) reference_pix_fmt=yuv444p12msble; nv_test_format=q416-12 ;;
        nv24) reference_pix_fmt=nv24; nv_test_format=nv24 ;;
        p410-10) reference_pix_fmt=p410le; nv_test_format=p410-10 ;;
        p412-12) reference_pix_fmt=p412le; nv_test_format=p412-12 ;;
        *) echo "unknown format $format" >&2; exit 2 ;;
    esac
    ffmpeg -nostdin -v error -xerror "${reference_options[@]}" -i "$input" -map 0:v:0 \
        -pix_fmt "$reference_pix_fmt" -fps_mode passthrough -f rawvideo -y "$tmp/ref.$nv_test_format"
    echo "$input"
    output=$(LIBVA_DRIVER_NAME=nvidia LIBVA_DRIVERS_PATH="$build" \
        NV_TEST_FORMAT="$nv_test_format" \
        NV_TEST_DRM="$node" NV_TEST_REFERENCE="$tmp/ref.$nv_test_format" NV_TEST_VIDEO="${size}x$frames" \
        LD_PRELOAD="$build/libva-mpeg2-egl.so" \
        ffmpeg -nostdin -v error -xerror -filter_threads 1 \
        -init_hw_device "drm=out:$node" -filter_hw_device out \
        -hwaccel vaapi -hwaccel_device "$node" -hwaccel_output_format vaapi \
        -i "$input" -map 0:v:0 -vf hwmap=mode=read,format=drm_prime -fps_mode passthrough \
        -f null - 2>&1) || { echo "$output" >&2; exit 1; }
    echo "$output"
    grep -qx "Matched $frames ${format^^} frames" <<<"$output"
}

source samples/va/common.sh
source samples/va/hevc.sh
