# genplayback.sh publishes the compressed input without decoding it.
if ! declare -F compare_resize >/dev/null; then
    compare_resize() {
        compare "$@"
    }
fi

encode() {
    local name=$1 size=$2 frames=$3 crf=$4 format=$5
    shift 5
    local pix_fmt reference_pix_fmt=()
    case $format in
        nv12) pix_fmt=yuv420p ;;
        p010) pix_fmt=yuv420p10le ;;
        *) echo "unknown format $format" >&2; exit 2 ;;
    esac
    ffmpeg -nostdin -y -v error -xerror -f lavfi -i "testsrc2=size=$size:rate=30" \
        -frames:v "$frames" -an -c:v libaom-av1 -cpu-used 8 -crf "$crf" -g "$frames" \
        -pix_fmt "$pix_fmt" "$@" -f ivf "$tmp/$name.ivf"
    compare "$tmp/$name.ivf" "$size" "$frames" "$format"
}

# Dynamic frame sizing with reference scaling inside one AV1 sequence. The
# sequence maximum stays 640x360 while individual frames change size.
encode_resize() {
    local name=$1 params=$2 format=$3
    local pix_fmt
    case $format in
        nv12) pix_fmt=yuv420p ;;
        p010) pix_fmt=yuv420p10le ;;
        *) echo "unknown format $format" >&2; exit 2 ;;
    esac
    if ! ffmpeg -hide_banner -encoders 2>/dev/null | grep libsvtav1 >/dev/null; then
        echo "Skipping AV1 resize fixture $name (libsvtav1 unavailable)" >&2
        return
    fi
    if ! ffmpeg -nostdin -y -v error -xerror -f lavfi -i "testsrc2=size=640x360:rate=30" \
        -frames:v 30 -an -c:v libsvtav1 -preset 10 -g 30 -pix_fmt "$pix_fmt" \
        -svtav1-params "$params" -f ivf "$tmp/$name.ivf" 2>/dev/null; then
        echo "Skipping AV1 resize fixture $name (libsvtav1 rejected resize parameters)" >&2
        return
    fi
    local sizes
    sizes=$(ffprobe -v error -c:v libdav1d -show_entries frame=width,height -of csv=p=0 "$tmp/$name.ivf" 2>/dev/null | sort -u | wc -l || true)
    if [[ ${sizes:-0} -lt 2 ]]; then
        echo "Skipping AV1 resize fixture $name (encoder did not change frame size)" >&2
        return
    fi
    compare_resize "$tmp/$name.ivf" 640x360 30 "$format"
}

# Additional frame sizes, quantizer categories, tiles and split export.
encode small 284x160 12 32 nv12
encode_resize resize-shrink "resize-mode=1:resize-denom=10:resize-kf-denom=8" nv12
encode_resize resize-grow "resize-mode=1:resize-denom=8:resize-kf-denom=10" nv12
if supports_profile VAProfileAV1Profile0 "${NV_TEST_HIGH_DEPTH:-}"; then
    encode_resize resize-10bit "resize-mode=1:resize-denom=10:resize-kf-denom=8" p010
fi
encode padded 398x258 12 32 nv12
encode category0 640x360 6 5 nv12
encode category1 640x360 6 20 nv12
encode tiles 640x360 8 32 nv12 -aom-params tile-columns=1:tile-rows=1
encode hd 1024x576 6 32 nv12

# AV1 Main 10-bit is part of VAProfileAV1Profile0 on capable hardware.
if supports_profile VAProfileAV1Profile0 "${NV_TEST_HIGH_DEPTH:-}"; then
    encode small-10bit 284x160 10 32 p010
    encode hd-10bit 1024x576 6 32 p010
    if ffmpeg -hide_banner -encoders 2>/dev/null | grep libsvtav1 >/dev/null; then
        ffmpeg -nostdin -y -v error -xerror -f lavfi -i "testsrc2=size=640x360:rate=30" \
            -frames:v 12 -an -threads 4 -g 12 -pix_fmt yuv420p10le -c:v libsvtav1 -preset 8 -crf 40 \
            -svtav1-params superres-mode=1:superres-denom=13:superres-kf-denom=13:enable-restoration=1 \
            -f ivf "$tmp/superres-10bit.ivf"
        compare "$tmp/superres-10bit.ivf" 640x360 12 p010
    else
        echo "Skipping AV1 10-bit super-resolution fixture (libsvtav1 unavailable)" >&2
    fi
else
    echo "Skipping AV1 10-bit extra fixture (hardware does not advertise VAProfileAV1Profile0)" >&2
fi

# Independent FFmpeg FATE streams supplement the generated encoder cases.
av1_fate_url=https://fate-suite.ffmpeg.org/av1
check_stream decode_model.ivf 240x100 24 \
    956947f45c96ea1f944fc2aac646d9088a307e436b2afc0477b9ae627babc7cd "$av1_fate_url" nv12
check_stream frames_refs_short_signaling.ivf 640x360 50 \
    d9136e7e427a1ec1423823f1d8cee37ed0aa354d16bb6607feb5413436810918 "$av1_fate_url" nv12
check_stream non_uniform_tiling.ivf 720x300 24 \
    c2bf1ba280ea19373a3a001b86b5ea4dbd0eacfb92011917b74866cb49ec90a7 "$av1_fate_url" nv12
check_stream seq_hdr_op_param_info.ivf 320x176 64 \
    f2412e136f620c521633c9ca5037de86c68a2cad6b8c01932ca0e18a0df969f8 "$av1_fate_url" nv12
