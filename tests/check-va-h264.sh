#!/usr/bin/env bash
# Compare native VA-API exports to FFmpeg software output in display order.
set -euo pipefail
cd "$(dirname "$0")/.."
build=$(realpath "${1:-build}")
node=${2:-/dev/dri/renderD128}
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

samples=${3:-${VA_SAMPLE_CACHE:-$build}/h264-samples}
mkdir -p "$samples"
cadence=${NV_TEST_CADENCE_MODULE:-}

compare() {
    local input=$1 size=$2 frames=$3 output
    echo "$input"
    : >"$tmp/sw.fields"
    : >"$tmp/va.fields"
    NV_TEST_CADENCE="$tmp/sw.fields" LD_PRELOAD="$cadence" \
        ffmpeg -nostdin -v error -xerror -hwaccel none -i "$input" -map 0:v:0 \
            -pix_fmt nv12 -fps_mode passthrough -f rawvideo -y "$tmp/ref.nv12"
    output=$(LIBVA_DRIVER_NAME=nvidia LIBVA_DRIVERS_PATH="$build" \
        NV_TEST_DRM="$node" NV_TEST_REFERENCE="$tmp/ref.nv12" NV_TEST_VIDEO="${size}x$frames" \
        NV_TEST_CADENCE="$tmp/va.fields" LD_PRELOAD="$build/libva-mpeg2-egl.so${cadence:+:$cadence}" \
        ffmpeg -nostdin -v error -xerror -filter_threads 1 \
        -init_hw_device "drm=out:$node" -filter_hw_device out \
        -hwaccel vaapi -hwaccel_device "$node" -hwaccel_output_format vaapi \
        -i "$input" -map 0:v:0 -vf hwmap=mode=read,format=drm_prime -fps_mode passthrough \
        -f null - 2>&1) || { echo "$output" >&2; exit 1; }
    echo "$output"
    grep -qx "Matched $frames NV12 frames" <<<"$output"
    if [[ -n $cadence ]]; then
        [[ $(wc -l <"$tmp/sw.fields") == "$frames" ]]
        if [[ -n ${4:-} ]]; then
            diff -u "$4" "$tmp/sw.fields"
        fi
        diff -u "$tmp/sw.fields" "$tmp/va.fields"
        echo "Matched $frames frame/field flags"
    fi
}

compare10() {
    local input=$1 size=$2 frames=$3 output
    echo "$input (P010)"
    ffmpeg -nostdin -v error -xerror -hwaccel none -i "$input" -map 0:v:0 \
        -pix_fmt p010le -fps_mode passthrough -f rawvideo -y "$tmp/ref.p010"
    output=$(LIBVA_DRIVER_NAME=nvidia LIBVA_DRIVERS_PATH="$build" \
        NV_TEST_FORMAT=p010 NV_TEST_DRM="$node" NV_TEST_REFERENCE="$tmp/ref.p010" NV_TEST_VIDEO="${size}x$frames" \
        LD_PRELOAD="$build/libva-mpeg2-egl.so" \
        ffmpeg -nostdin -v error -xerror -filter_threads 1 \
        -init_hw_device "drm=out:$node" -filter_hw_device out \
        -hwaccel vaapi -hwaccel_device "$node" -hwaccel_output_format vaapi \
        -i "$input" -map 0:v:0 -vf hwmap=mode=read,format=drm_prime -fps_mode passthrough \
        -f null - 2>&1) || { echo "$output" >&2; exit 1; }
    echo "$output"
    grep -qx "Matched $frames P010 frames" <<<"$output"
}

compare422() {
    local input=$1 width=$2 height=$3 frames=$4 format=$5
    local reference_pix_fmt
    case $format in
        p208) reference_pix_fmt=nv16 ;;
        p210) reference_pix_fmt=p210le ;;
        *) echo "unknown format $format" >&2; exit 2 ;;
    esac
    echo "$input ($format)"
    ffmpeg -nostdin -v error -xerror -hwaccel none -i "$input" -map 0:v:0 \
        -pix_fmt "$reference_pix_fmt" -fps_mode passthrough -f rawvideo -y "$tmp/ref.$format"
    output=$(LIBVA_DRIVER_NAME=nvidia LIBVA_DRIVERS_PATH="$build" \
        "$build/va-h264-422-egl" "$input" "$tmp/ref.$format" "$format" \
        "$width" "$height" "$node" 2>&1) || { echo "$output" >&2; exit 1; }
    echo "$output"
    grep -qx "Matched $frames ${format^^} frames" <<<"$output"
}

source samples/va/common.sh
source samples/va/h264.sh

# Large software references are opt-in. Four slices cross the 16-bit
# first_mb_in_slice boundary in the VA slice parameter buffer.
if [[ ${NV_TEST_H264_8K:-0} == 1 ]]; then
    for depth in 8 10; do
        pix_fmt=yuv420p
        check=compare
        if [[ $depth == 10 ]]; then
            pix_fmt=yuv420p10le
            check=compare10
        fi
        ffmpeg -nostdin -v error -f lavfi -i testsrc2=size=7680x4320:rate=24 \
            -frames:v 6 -pix_fmt "$pix_fmt" -c:v libx264 -threads 4 -preset veryfast \
            -x264-params 'bframes=2:b-adapt=0:ref=2:slices=4:keyint=24:scenecut=0' \
            "$tmp/8k-$depth.mp4"
        "$check" "$tmp/8k-$depth.mp4" 7680x4320 6
    done
    ffmpeg -nostdin -v error -f lavfi -i testsrc2=size=8192x8192:rate=24 \
        -frames:v 3 -c:v libx264 -threads 4 -preset veryfast \
        -x264-params 'bframes=1:b-adapt=0:ref=2:slices=1:keyint=24:scenecut=0' \
        "$tmp/8192-square.mp4"
    compare "$tmp/8192-square.mp4" 8192x8192 3

    # FFmpeg's VA client does not expose H.264 High 4:2:2.
    for format in p208 p210; do
        pix_fmt=yuv422p
        if [[ $format == p210 ]]; then
            pix_fmt=yuv422p10le
        fi
        ffmpeg -nostdin -v error -xerror -f lavfi -i testsrc2=size=7680x4320:rate=24 \
            -frames:v 4 -pix_fmt "$pix_fmt" -c:v libx264 -profile:v high422 -threads 4 -preset veryfast \
            -x264-params 'bframes=0:ref=1:slices=1:keyint=4:min-keyint=4:scenecut=0' \
            "$tmp/8k-$format.h264"
        compare422 "$tmp/8k-$format.h264" 7680 4320 4 "$format"
    done
fi
