#!/usr/bin/env bash
# Compare VC-1 VA output with independent VDPAU and CUVID decoders.
set -euo pipefail
cd "$(dirname "$0")/.."
build=$(realpath "${1:-build}")
node=${2:-/dev/dri/renderD128}
samples=${3:-${VA_SAMPLE_CACHE:-$build}/vc1-samples}
mkdir -p "$samples"
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

fetch() {
    local name=$1 url=$2 hash=$3
    local path="$samples/$name"
    if [[ ! -f $path ]]; then
        curl -fsSL --retry 2 --max-time 120 "$url" -o "$tmp/fetch"
        printf '%s  %s\n' "$hash" "$tmp/fetch" | sha256sum --check --status
        mv "$tmp/fetch" "$path"
    fi
    printf '%s  %s\n' "$hash" "$path" | sha256sum --check --status
}

fate=https://fate-suite.ffmpeg.org/vc1
fetch SA00040.vc1 "$fate/SA00040.vc1" 898035e63cfe0ddb1cc2c8749d7dafdfcc1b12fe5dac7e5b65941e6c4e41c860
fetch SA00050.vc1 "$fate/SA00050.vc1" 29cf8bebc87be73a1b7a6169aff4c1c36d8891a20c200da7676560fefe3e461c
fetch SA10091.vc1 "$fate/SA10091.vc1" c60a0da89873b40d7e436f1c29757c6cc71f3c51f2ac2ea8c6bd023762c94b6c
fetch SA20021.vc1 "$fate/SA20021.vc1" 99098ebb84a71b3a62d48988d79169843d73dbfd12c620961ab5f1973a9f1b05
fetch SA10143.vc1 "$fate/SA10143.vc1" 5d4a5dff66ca45f32331810fc7f845ab0600850a0ee97d05db32572bb588222e
fetch ilaced_twomv.vc1 "$fate/ilaced_twomv.vc1" 8052c6f2514d7b9e0e6322b4cde440a590cbf6c7e97487336eafa4145ba74d30
fetch SMM0005.rcv "$fate/SMM0005.rcv" 2de6e6efe960bb0d93b0bfc0229e0b3b1fcdca72eb4b3e290de5f24fafa456f9

python3 tests/gen-vc1-interlace.py "$samples" "$tmp"

compare_reference() {
    local input=$1 size=$2 frames=$3 ref=$4 label=$5
    if [[ ! -s $ref ]]; then
        echo "Skipping $input ($label reference unavailable)" >&2
        return 0
    fi
    echo "$input ($label exact)"
    local output
    output=$(LIBVA_DRIVER_NAME=nvidia LIBVA_DRIVERS_PATH="$build" \
        NV_TEST_DRM="$node" NV_TEST_REFERENCE="$ref" NV_TEST_VIDEO="${size}x$frames" \
        NV_TEST_MAX_DELTA=0 LD_PRELOAD="$build/libva-mpeg2-egl.so" \
        ffmpeg -nostdin -v error -filter_threads 1 \
        -init_hw_device "drm=out:$node" -filter_hw_device out \
        -hwaccel vaapi -hwaccel_device "$node" -hwaccel_output_format vaapi \
        -i "$input" -map 0:v:0 -vf hwmap=mode=read,format=drm_prime -fps_mode passthrough \
        -f null - 2>&1) || { echo "$output" >&2; exit 1; }
    echo "$output" | grep -E 'EGL renderer|Matched|peak|frame [0-9]+' | tail -3
    grep -qx "Matched $frames NV12 frames" <<<"$output"
}

vdpau_available=
if command -v vdpauinfo >/dev/null 2>&1 && vdpauinfo >/dev/null 2>&1; then
    vdpau_available=1
else
    echo "Skipping VDPAU reference checks (no working VDPAU display)" >&2
fi
cuda_available=
if ffmpeg -nostdin -v error -xerror -hwaccel cuda -i "$samples/SA00050.vc1" \
    -frames:v 1 -pix_fmt nv12 -f rawvideo -y "$tmp/cuda-probe.nv12" >/dev/null 2>&1; then
    cuda_available=1
else
    echo "Skipping CUVID reference checks (CUDA decode unavailable)" >&2
fi

compare_vdpau() {
    local input=$1 size=$2 frames=$3
    local ref="$tmp/vdpau.nv12"
    rm -f "$ref"
    if ! ffmpeg -nostdin -v error -hwaccel vdpau -hwaccel_output_format vdpau \
        -i "$input" -map 0:v:0 -vf hwdownload,format=nv12 -fps_mode passthrough \
        -f rawvideo -y "$ref" >"$tmp/ref.log" 2>&1; then
        echo "VDPAU reference decode failed for $input" >&2
        cat "$tmp/ref.log" >&2
        exit 1
    fi
    compare_reference "$input" "$size" "$frames" "$ref" VDPAU
}

compare_cuvid() {
    local input=$1 size=$2 frames=$3
    local ref="$tmp/cuvid.nv12"
    rm -f "$ref"
    if ! ffmpeg -nostdin -v error -xerror -hwaccel cuda -hwaccel_output_format cuda \
        -i "$input" -map 0:v:0 -vf hwdownload,format=nv12 -fps_mode passthrough \
        -f rawvideo -y "$ref" >"$tmp/ref.log" 2>&1; then
        echo "CUVID reference decode failed for $input" >&2
        cat "$tmp/ref.log" >&2
        exit 1
    fi
    compare_reference "$input" "$size" "$frames" "$ref" CUVID
}

if [[ -z $vdpau_available && -z $cuda_available ]]; then
    exit 77
else
    for spec in \
        "$samples/SA00040.vc1 176x144 15" \
        "$samples/SA00050.vc1 320x240 30" \
        "$samples/SA10091.vc1 720x480 30" \
        "$samples/SA20021.vc1 704x480 60" \
        "$samples/SA10143.vc1 720x480 30" \
        "$samples/ilaced_twomv.vc1 1920x1080 13" \
        "$tmp/bff.vc1 720x480 30" \
        "$tmp/field-bi.vc1 720x480 30" \
        "$tmp/frame-bi.vc1 1920x1080 13" \
        "$tmp/field-ii.vc1 720x480 30" \
        "$tmp/field-pi.vc1 720x480 30" \
        "$tmp/mixed-bff.vc1 1920x1080 13"; do
        set -- $spec
        if [[ -n $vdpau_available ]]; then
            compare_vdpau "$1" "$2" "$3"
        fi
        if [[ -n $cuda_available ]] && [[ $1 != */field-bi.vc1 ]]; then
            # CUVID disagrees with software on field-coded BI pairs in field-bi.
            compare_cuvid "$1" "$2" "$3"
        fi
    done

    # Main Profile conformance: VDPAU and VA agree with the ST 421 rules on
    # SMM0005 where stock FFmpeg software does not.
    if [[ -n $vdpau_available ]]; then
        ref="$tmp/vdpau-main.nv12"
        if ffmpeg -nostdin -v error -hwaccel vdpau -hwaccel_output_format vdpau \
            -i "$samples/SMM0005.rcv" -map 0:v:0 -vf hwdownload,format=nv12 \
            -fps_mode passthrough -f rawvideo -y "$ref" >"$tmp/ref.log" 2>&1; then
            compare_reference "$samples/SMM0005.rcv" 720x480 24 "$ref" VDPAU
        else
            cat "$tmp/ref.log" >&2
            exit 1
        fi
    fi
    if [[ -n $cuda_available ]]; then
        ref="$tmp/cuvid-main.nv12"
        if ffmpeg -nostdin -v error -hwaccel cuda -hwaccel_output_format cuda \
            -i "$samples/SMM0005.rcv" -map 0:v:0 -vf hwdownload,format=nv12 \
            -fps_mode passthrough -f rawvideo -y "$ref" >"$tmp/ref.log" 2>&1; then
            compare_reference "$samples/SMM0005.rcv" 720x480 24 "$ref" CUVID
        else
            cat "$tmp/ref.log" >&2
            exit 1
        fi
    fi

    # VDPAU applies progressive Advanced Profile luma mappings in the same
    # way as the standard. Chroma-only and interlaced mapped pictures are
    # excluded because VDPAU loses one field or omits the chroma-only map.
    if [[ -n $vdpau_available ]]; then
        for value in {0..7}; do
            input="$tmp/vdpau-map-y$value.vc1"
            python3 tests/gen-vc1-range.py "$samples/SA00050.vc1" "$input" "$value" -
            compare_vdpau "$input" 320x240 30
            input="$tmp/vdpau-map-uv$value.vc1"
            python3 tests/gen-vc1-range.py "$samples/SA00050.vc1" "$input" 3 "$value"
            compare_vdpau "$input" 320x240 30
        done
    fi
fi

echo "Matched all available independent VC-1 reference checks"
