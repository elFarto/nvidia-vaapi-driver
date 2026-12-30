#!/usr/bin/env bash
# Compare VC-1 streams with FFmpeg software decode in display order.
set -euo pipefail
cd "$(dirname "$0")/.."
build=$(realpath "${1:-build}")
node=${2:-/dev/dri/renderD128}
samples=${3:-${VA_SAMPLE_CACHE:-$build}/vc1-samples}
mkdir -p "$samples"
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
cadence=${NV_TEST_CADENCE_MODULE:-}

compare() {
    local input=$1 output probe=
    if [[ -n ${4:-} && -n $cadence ]]; then
        probe=$cadence
        : >"$tmp/sw.fields"
        : >"$tmp/va.fields"
    fi
    echo "$input"
    NV_TEST_CADENCE="$tmp/sw.fields" LD_PRELOAD="$probe" \
        ffmpeg -nostdin -v error -xerror -hwaccel none \
        -i "${5:-$input}" -map 0:v:0 -vf "${6:-format=nv12}" -fps_mode passthrough \
        -f rawvideo -y "$tmp/ref.nv12"
    output=$(LIBVA_DRIVER_NAME=nvidia LIBVA_DRIVERS_PATH="$build" \
        NV_TEST_DRM="$node" NV_TEST_REFERENCE="$tmp/ref.nv12" NV_TEST_VIDEO="${2}x$3" \
        NV_TEST_CADENCE="$tmp/va.fields" LD_PRELOAD="$build/libva-mpeg2-egl.so${probe:+:$probe}" \
        ffmpeg -nostdin -v error -xerror -filter_threads 1 \
        -init_hw_device "drm=out:$node" -filter_hw_device out \
        -hwaccel vaapi -hwaccel_device "$node" -hwaccel_output_format vaapi \
        -i "$input" -map 0:v:0 -vf hwmap=mode=read,format=drm_prime -fps_mode passthrough \
        -f null - 2>&1) || { echo "$output" >&2; exit 1; }
    # FFmpeg logs its software scaling warning even on the VA path.
    if [[ -n ${5:-} ]]; then
        sed '/scaling is not supported, expect wrong picture/d; /Last message repeated/d' <<<"$output"
    else
        echo "$output"
    fi
    grep -qx "Matched $3 NV12 frames" <<<"$output"
    if [[ -n $probe ]]; then
        diff -u "$4" "$tmp/sw.fields"
        diff -u "$tmp/sw.fields" "$tmp/va.fields"
        echo "Matched $(tr -d '\n' <"$tmp/va.fields" | wc -c) display fields"
    fi
}

source samples/va/common.sh
source samples/va/vc1.sh
