#!/usr/bin/env bash
# Collect the same streams used by the EGL checks without requiring a decoder.
set -euo pipefail
build=$(realpath "$1")
codec=$2
shift 2
dest=$(dirname "$(realpath "$1")")
cache=$(realpath "${VA_SAMPLE_CACHE:-$build}")
cd "$(dirname "$0")/.."
stage=$(mktemp -d "$build/.playback.XXXXXX")
trap 'rm -rf "$stage"' EXIT
mkdir -p "$stage/videos" "$cache"/{h264,vc1}-samples

export NV_TEST_MEDIA="$build/tests/fixtures"
source samples/va/common.sh
# The playback inventory includes profiles unsupported by the generating host.
supports_profile() { return 0; }
NV_TEST_VC1_UV_ONLY=1
NV_TEST_MPEG4_FIELD_B=software

# The hardware scripts compare each stream as it is produced. Here we publish
# only compressed inputs, leaving raw frames, pass logs and cadence files behind.
compare() {
    local input=$1 name=${1##*/} family=$codec
    [[ $input != "$NV_TEST_MEDIA/"* ]] || return 0
    case $name in
        vp8-altref.ivf) name=altref.ivf ;;
        short-*.avi) family=h263 ;;
        *.rcv|sb-*.avi) family=wmv3 ;;
        *.26l|*.264|*.jvt) name=${name%.*}.h264 ;;
        *.jvt-bff.h264|*.264-bff.h264|*.mp4-bff.h264) name=${name%.*-bff.h264}-bff.h264 ;;
    esac
    cp "$input" "$stage/videos/$family-va-$name"
}
compare10() { compare "$@"; }
compare422() { compare "$@"; }
verify_stream() { compare "$@"; }

tmp="$stage/$codec"
samples="$cache/$codec-samples"
mkdir -p "$tmp"
case "$codec" in
    mpeg2)
        python3 samples/va/mpeg2.py "$tmp"
        for clip in "$tmp/"*.m2v; do compare "$clip"; done ;;
    browser)
        sh samples/gencodec-test.sh "$stage" ;;
    *)
        # Do not pass output filenames as positional recipe arguments.
        ( set --; source "samples/va/$codec.sh" ) ;;
esac

for output in "$@"; do
    if [[ ! -s "$stage/videos/${output##*/}" ]]; then
        echo "Missing playback output $output" >&2
        exit 1
    fi
done
for output in "$@"; do
    mv "$stage/videos/${output##*/}" "$dest/"
done
