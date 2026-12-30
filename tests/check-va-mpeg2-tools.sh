#!/usr/bin/env bash
# Decode the generated bitstreams through VDPAU and compare both VA export planes.
set -euo pipefail
cd "$(dirname "$0")/.."
build=$(realpath "${1:-build}")
node=${2:-/dev/dri/renderD128}
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
cadence=${NV_TEST_CADENCE_MODULE:-}
python3 samples/va/mpeg2.py "$tmp"
for input in "$tmp/"*.m2v; do
    echo "${input##*/}"
    height=360
    width=640
    if [[ $input == */frame-wrap1280-* ]]; then
        width=1280
    fi
    if [[ ${input##*/} =~ ^profile-.*-([0-9]+)x([0-9]+)\.m2v$ ]]; then
        width=${BASH_REMATCH[1]}
        height=${BASH_REMATCH[2]}
    fi
    reference=$input
    if [[ -f $input.ref ]]; then
        reference=$input.ref
    fi
    ffmpeg -nostdin -v error -xerror -y -hwaccel vdpau -hwaccel_output_format vdpau \
        -i "$reference" -vf hwdownload,format=nv12,crop=$width:$height:0:0 -fps_mode passthrough -f rawvideo "$tmp/ref.nv12"
    : > "$tmp/va.fields"
    output=$(LIBVA_DRIVER_NAME=nvidia LIBVA_DRIVERS_PATH="$build" \
        NV_TEST_DRM="$node" NV_TEST_REFERENCE="$tmp/ref.nv12" NV_TEST_VIDEO="${width}x${height}x12" \
        NV_TEST_CADENCE="$tmp/va.fields" NV_TEST_CADENCE_DETAIL=1 LD_PRELOAD="$build/libva-mpeg2-egl.so${cadence:+:$cadence}" \
        ffmpeg -nostdin -v error -xerror -filter_threads 1 \
        -init_hw_device "drm=out:$node" -filter_hw_device out \
        -hwaccel vaapi -hwaccel_device "$node" -hwaccel_output_format vaapi \
        -i "$input" -vf format=vaapi,hwmap=mode=read,format=drm_prime \
        -fps_mode passthrough -f null - 2>&1) || { echo "$output" >&2; exit 1; }
    echo "$output"
    grep -qx 'Matched 12 NV12 frames' <<<"$output"
    if [[ -n $cadence ]]; then
        # Progressive/interlaced, top-field-first flag, extra field periods.
        # Keep the expected display cycles independent of the bitstream writer.
        case ${input##*/} in
            pulldown-32-tff.m2v) cycle=(PT1 PB0 PB1 PT0) ;;
            pulldown-32-bff.m2v) cycle=(PB1 PT0 PT1 PB0) ;;
            pulldown-23-tff.m2v) cycle=(PT0 PT1 PB0 PB1) ;;
            pulldown-23-bff.m2v) cycle=(PB0 PB1 PT0 PT1) ;;
            repeat-progressive.m2v) cycle=(PB0 PB2 PT4) ;;
            *-tff.m2v) cycle=(IT0) ;;
            *-bff.m2v) cycle=(IB0) ;;
            *) cycle=(PB0) ;;
        esac
        for ((i=0; i<12; i++)); do
            echo "${cycle[i % ${#cycle[@]}]}"
        done > "$tmp/expected.fields"
        diff -u "$tmp/expected.fields" "$tmp/va.fields"
    fi
done
