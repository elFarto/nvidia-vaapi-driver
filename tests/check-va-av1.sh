#!/usr/bin/env bash
# Compare native AV1 exports in display order with dav1d.
set -euo pipefail
cd "$(dirname "$0")/.."
build=$(realpath "${1:-build}")
node=${2:-/dev/dri/renderD128}
samples=${3:-"${VA_SAMPLE_CACHE:-$build}/av1-samples"}
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

compare() {
    local input=$1 size=$2 frames=$3 format=$4 split=${5:-}
    local reference_pix_fmt nv_test_format
    case $format in
        nv12) reference_pix_fmt=nv12; nv_test_format=nv12 ;;
        p010) reference_pix_fmt=p010le; nv_test_format=p010 ;;
        *) echo "unknown format $format" >&2; exit 2 ;;
    esac
    local reference="$tmp/ref.$nv_test_format"
    ffmpeg -nostdin -y -v error -xerror -c:v libdav1d -filmgrain 1 -i "$input" -map 0:v:0 \
        -pix_fmt "$reference_pix_fmt" -fps_mode passthrough -f rawvideo "$reference"
    echo "$input"
    local -a env=(
        LIBVA_DRIVER_NAME=nvidia LIBVA_DRIVERS_PATH="$build"
        NV_TEST_FORMAT="$nv_test_format"
        NV_TEST_DRM="$node" NV_TEST_REFERENCE="$reference" NV_TEST_VIDEO="${size}x$frames"
        LD_PRELOAD="$build/libva-mpeg2-egl.so"
    )
    if [[ $split == split ]]; then
        env+=(NVD_SPLIT_PLANES=1)
    fi
    local output
    output=$(env "${env[@]}" ffmpeg -nostdin -v error -xerror -filter_threads 1 \
        -init_hw_device "drm=out:$node" -filter_hw_device out \
        -hwaccel vaapi -hwaccel_device "$node" -hwaccel_output_format vaapi \
        -i "$input" -map 0:v:0 -vf hwmap=mode=read,format=drm_prime -fps_mode passthrough \
        -f null - 2>&1) || { echo "$output" >&2; exit 1; }
    echo "$output"
    grep -qx "Matched $frames ${format^^} frames" <<<"$output"
}

compare_resize() {
    local input=$1 size=$2 frames=$3 format=$4
    local reference_pix_fmt
    case $format in
        nv12) reference_pix_fmt=nv12 ;;
        p010) reference_pix_fmt=p010le ;;
        *) echo "unknown format $format" >&2; exit 2 ;;
    esac
    local reference="$tmp/ref-resize.$reference_pix_fmt"
    local output_file="$tmp/hw-resize.$reference_pix_fmt"
    ffmpeg -nostdin -y -v error -xerror -c:v libdav1d -filmgrain 1 -i "$input" -map 0:v:0 \
        -noautoscale -pix_fmt "$reference_pix_fmt" -fps_mode passthrough -f rawvideo "$reference"
    echo "$input"
    local -a env=(
        LIBVA_DRIVER_NAME=nvidia LIBVA_DRIVERS_PATH="$build"
        NV_TEST_FORMAT="$format" NV_TEST_DRM="$node" NV_TEST_VIDEO="${size}x$frames"
    )
    local output
    output=$(env "${env[@]}" ffmpeg -nostdin -v error -xerror -filter_threads 1 -reinit_filter 1 \
        -init_hw_device "drm=out:$node" -filter_hw_device out \
        -hwaccel vaapi -hwaccel_device "$node" -hwaccel_output_format vaapi \
        -i "$input" -map 0:v:0 -vf "hwdownload,format=$reference_pix_fmt" \
        -fps_mode passthrough -pix_fmt "$reference_pix_fmt" -noautoscale \
        -f rawvideo -y "$output_file" 2>&1) || { echo "$output" >&2; exit 1; }
    echo "$output"
    cmp -s "$reference" "$output_file" || {
        echo "AV1 resize output differs from dav1d: $input" >&2
        exit 1
    }
    echo "Matched $frames ${format^^} resized frames"
}

source samples/va/common.sh
source samples/va/av1.sh
