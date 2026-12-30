#!/bin/sh
# Build a self-contained browser codec test page from the existing samples.
set -eu

root=$(CDPATH= cd -- "$(dirname "$0")/.." && pwd)
out=${1:-"$root/build/codec-test"}
sibling=${VA_API_NVIDIA_SAMPLES:-}
compat=${NV_TEST_MEDIA:-"$root/samples/compat"}
ffmpeg=${FFMPEG:-ffmpeg}
videos="$out/videos"

mkdir -p "$videos"
cp -f "$root/samples/codec-test.html" "$out/index.html"

# Generate colour bars locally unless a reference directory was requested.
bars() {
    name=$1
    src=$2
    shift 2
    if [ -n "$sibling" ]; then
        cp -f "$sibling/$src" "$videos/$name"
    else
        "$ffmpeg" -nostdin -y -v error -xerror -f lavfi -i smptebars=size=640x360:rate=30 \
            -frames:v 120 -an "$@" -movflags +faststart "$videos/$name"
    fi
}

require_compat() {
    name=$1
    if [ ! -f "$compat/$name" ]; then
        echo "missing test sample: $compat/$name (use the codec-test target)" >&2
        exit 1
    fi
}

bars mpeg2-main.mp4 smptebars_mpeg2.mp4 -c:v mpeg2video -profile:v main
bars mpeg4-simple.mp4 smptebars_mpeg4.mp4 -c:v mpeg4 -profile:v 0
for profile in baseline main high; do
    label=$profile
    if [ "$profile" = baseline ]; then label=constrained-baseline; fi
    bars "h264-$label.mp4" "smptebars_h264_$(echo "$label" | tr - _).mp4" \
        -c:v libx264 -profile:v "$profile" -pix_fmt yuv420p
done

hevc() {
    bars "$1.mp4" "smptebars_hevc_$2bit.mp4" -c:v libx265 -preset fast \
        -x265-params pools=none:frame-threads=1:log-level=error -pix_fmt "$3" -tag:v hvc1
}
hevc hevc-8-main 8 yuv420p
hevc hevc-10-main10 10 yuv420p10le
hevc hevc-12-main12 12 yuv420p12le
hevc hevc-422-10 422_10 yuv422p10le
hevc hevc-422-12 422_12 yuv422p12le
bars vp9-8.mp4 smptebars_vp9.mp4 -c:v libvpx-vp9 -cpu-used 4
bars vp9-10.mp4 smptebars_vp9_10bit.mp4 -c:v libvpx-vp9 -cpu-used 4 -pix_fmt yuv420p10le
bars av1-8-main.mp4 smptebars_av1.mp4 -c:v libaom-av1 -cpu-used 8

require_compat vp8-ip.ivf
require_compat vp9-inter-12bit.ivf
require_compat av1-inter-10bit.ivf
require_compat vc1-ip.vc1

# Remux the short test fixtures into containers a browser can open.
"$ffmpeg" -nostdin -y -v error -xerror -f ivf -i "$compat/vp8-ip.ivf" -c:v copy "$videos/vp8-8.webm"
"$ffmpeg" -nostdin -y -v error -xerror -f ivf -i "$compat/vp9-inter-12bit.ivf" -c:v copy "$videos/vp9-12.webm"
"$ffmpeg" -nostdin -y -v error -xerror -f ivf -i "$compat/av1-inter-10bit.ivf" -c:v copy -movflags +faststart "$videos/av1-10-main10.mp4"
"$ffmpeg" -nostdin -y -v error -xerror -f vc1 -i "$compat/vc1-ip.vc1" -c:v copy -movflags +faststart "$videos/vc1-advanced.mp4"

# Generate the remaining profiles that have no ready sample.
gen() {
    "$ffmpeg" -nostdin -y -v error -xerror -f lavfi -i "testsrc2=size=640x360:rate=30" -t 4 -an "$@"
}

gen -c:v libx264 -preset veryfast -profile:v high10 -pix_fmt yuv420p10le -movflags +faststart "$videos/h264-high10.mp4"
gen -c:v libx264 -preset veryfast -profile:v high422 -pix_fmt yuv422p -movflags +faststart "$videos/h264-high422.mp4"
gen -c:v mpeg4 -profile:v 15 -pix_fmt yuv420p -q:v 4 "$videos/mpeg4-asp.mp4"
"$ffmpeg" -nostdin -y -v error -xerror -f lavfi -i "testsrc2=size=640x360:rate=30" -t 4 -an \
    -c:v h263 -s 176x144 -r 15 "$videos/h263-baseline.3gp"

# Verify every option in the page has a matching file.
for name in $(sed -n 's/.*<option value="\([^"]*\)".*/\1/p' "$out/index.html"); do
    if [ ! -f "$videos/$name" ]; then
        echo "missing generated video: $videos/$name" >&2
        exit 1
    fi
done

printf 'Codec test page: %s/index.html\n' "$out"
printf 'Serve it with: python3 -m http.server -d %s 8000\n' "$out"
