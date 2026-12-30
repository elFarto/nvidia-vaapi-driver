encode() {
    local name=$1 size=$2 frames=$3 gop=$4
    shift 4
    ffmpeg -nostdin -v error -xerror -f lavfi -i "testsrc2=size=$size:rate=30" \
        -frames:v "$frames" -an -c:v libvpx -pix_fmt yuv420p -crf 25 -b:v 2M \
        -g "$gop" -auto-alt-ref 0 -lag-in-frames 0 "$@" -f ivf "$tmp/$name.ivf"
    verify_stream "$tmp/$name.ivf" "$size" "$frames"
}

encode small 284x160 12 12
encode padded 398x258 20 10
encode keys 640x360 36 12
encode hd 1920x1080 12 12
encode segmented 640x360 24 12 -error-resilient 1
for slices in 2 4 8; do
    encode "slices-$slices" 640x360 12 12 -slices "$slices"
done

# Exercise each interpolation/filter version with 1, 2, 4 and 8 token
# partitions. Enable independent partitions in the 4- and 8-partition cases.
for version in 0 1 2 3; do
    if (( version > 0 )); then
        encode "v$version-default" 398x258 12 6 -profile:v "$version"
    fi
    for partitions in 1 2 4 8; do
        flags=default
        if (( partitions >= 4 )); then
            flags=default+partitions
        fi
        encode "v$version-p$partitions-resilient" 398x258 12 6 \
            -profile:v "$version" -slices "$partitions" -error-resilient "$flags"
    done
done

# Two-pass alternate references produce hidden frames and reference copies.
altref="$tmp/altref"
mkdir -p "$altref"
set -- -f lavfi -i testsrc2=size=640x360:rate=30 -frames:v 24 -an \
    -c:v libvpx -pix_fmt yuv420p -crf 25 -b:v 1M -g 12 \
    -auto-alt-ref 1 -lag-in-frames 8 -passlogfile "$altref/log"
ffmpeg -nostdin -v error -y "$@" -pass 1 -f null -
ffmpeg -nostdin -v error -y "$@" -pass 2 -f ivf "$altref/vp8-altref.ivf"
verify_stream "$altref/vp8-altref.ivf" 640x360 24
