#!/usr/bin/env bash
# Check the entire visible NV12 stream in display order against RTX 5070 EGL captures.
set -euo pipefail
ffmpeg=${1:?Usage: verify.sh /path/to/ffmpeg [sample-directory]}
samples=${2:-build/vc1-main}
mkdir -p "$samples"
tmp=$(mktemp -d)
trap 'rm -f "$tmp/sample"; rmdir "$tmp"' EXIT

check() {
    local url=$1 frames=$2 source_hash=$3 expected=$4 actual
    local name=${url##*/} input="$samples/${url##*/}"
    if [[ ! -f "$input" ]]; then
        curl -fsSL --retry 2 --max-time 120 "$url" -o "$tmp/sample"
        printf '%s  %s\n' "$source_hash" "$tmp/sample" | sha256sum -c --status
        mv "$tmp/sample" "$input"
    fi
    printf '%s  %s\n' "$source_hash" "$input" | sha256sum -c --status ||
        { echo "$input failed input verification" >&2; return 1; }

    # SMM0005 reports an EOF demux error after its last complete packet.
    # Verify all bytes, including the final delayed picture, without -xerror.
    actual=$("$ffmpeg" -nostdin -v error -hwaccel none -i "$input" \
        -map 0:v:0 -pix_fmt nv12 -fps_mode passthrough -f rawvideo - |
        sha256sum)
    if [[ ${actual%% *} != "$expected" ]]; then
        echo "$name failed, expected $expected, got ${actual%% *}" >&2
        return 1
    fi
    echo "$name matched all $frames frames"
}

check https://fate-suite.ffmpeg.org/vc1/SMM0005.rcv 24 \
    2de6e6efe960bb0d93b0bfc0229e0b3b1fcdca72eb4b3e290de5f24fafa456f9 \
    0596e24c100c33b5b641c3faee43f5f3507af5e4206b851c15d9e5395e2f78f7
wmv=https://samples.ffmpeg.org/V-codecs/WMV9/B-frames
check "$wmv/bloodyback.wmv" 1769 \
    91812851d0a5cdbc8e455e08eb25391ffb0c91dbc01e0f6bd0eb584a15c06e47 \
    47b0415d731a7e6161b9efa68d7d16ba40dac318e076ade964da23dd73560d29
check "$wmv/guitar.wmv" 4886 \
    0cb5e2a04f6d07d4a39e553f424ef3b62a02608a1eb5ca45ae44fd549adc3730 \
    6a5f019779c0aff267e7384cc52e2eaba67024fb4c1414de1d1665b0fcf55f9d
