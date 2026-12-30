fate_url=https://fate-suite.ffmpeg.org/h264-conformance
compare "${NV_TEST_MEDIA:-samples/compat}/h264-ip.h264" 640x360 12
for profile in main high; do
    ffmpeg -nostdin -v error -f lavfi -i testsrc2=size=640x360:rate=24 \
        -frames:v 48 -c:v libx264 -profile:v "$profile" -threads 1 \
        -x264-params 'bframes=3:b-adapt=0:ref=4:slices=4:keyint=24:scenecut=0' \
        "$tmp/$profile.mp4"
    compare "$tmp/$profile.mp4" 640x360 48
done

# FATE High profile conformance exercises IDR long-term marking, adaptive
# MMCO reassignment and long-term frame index reuse.
check_stream FRext/FRExt_MMCO4_Sony_B.264 352x288 60 0704a0b6a784eac78b1eca3636439e23704d4d87a9faa3e655c19ad28331edf0

# Non-macroblock crop, odd macroblock width, all 16 DPB entries and
# temporal direct prediction exercise motion-slot reuse.
ffmpeg -nostdin -v error -f lavfi -i testsrc2=size=398x258:rate=24 \
    -frames:v 96 -c:v libx264 -profile:v high -threads 1 \
    -x264-params 'ref=16:bframes=3:b-adapt=0:direct=temporal:keyint=96:scenecut=0' \
    "$tmp/temporal.mp4"
compare "$tmp/temporal.mp4" 398x258 96

# B-pyramid references, frequent IDR resets and multiple slices churn the
# sixteen-reference DPB while preserving stable firmware positions.
ffmpeg -nostdin -v error -f lavfi -i testsrc2=size=398x258:rate=24 \
    -frames:v 144 -c:v libx264 -profile:v high -threads 1 \
    -x264-params 'ref=16:bframes=5:b-adapt=2:b-pyramid=normal:direct=temporal:keyint=48:min-keyint=48:scenecut=0:slices=3' \
    "$tmp/dpb-stress.mp4"
compare "$tmp/dpb-stress.mp4" 398x258 144

# No B pictures and one reference make frame_num wrap within the GOP.
ffmpeg -nostdin -v error -f lavfi -i testsrc2=size=284x160:rate=24 \
    -frames:v 40 -c:v libx264 -profile:v baseline -threads 1 \
    -x264-params 'ref=1:bframes=0:keyint=48:scenecut=0' "$tmp/wrap.h264"
compare "$tmp/wrap.h264" 284x160 40

ffmpeg -nostdin -v error -f lavfi -i testsrc2=size=1920x1080:rate=24 \
    -frames:v 16 -c:v libx264 -profile:v high -threads 2 \
    -x264-params 'cqm=jvt:ref=3:bframes=2:b-adapt=0' "$tmp/scaling.mp4"
compare "$tmp/scaling.mp4" 1920x1080 16

# High 10 progressive uses P010 and the NEW_H264 backend on Blackwell.
if supports_profile VAProfileH264High10 "${NV_TEST_HIGH_DEPTH:-}"; then
    ffmpeg -nostdin -v error -f lavfi -i testsrc2=size=640x360:rate=24 \
        -frames:v 48 -pix_fmt yuv420p10le -c:v libx264 -profile:v high10 -threads 1 \
        -x264-params 'bframes=3:b-adapt=0:ref=4:slices=4:keyint=24:scenecut=0' \
        "$tmp/high10.mp4"
    compare10 "$tmp/high10.mp4" 640x360 48
    ffmpeg -nostdin -v error -f lavfi -i testsrc2=size=398x258:rate=24 \
        -frames:v 32 -pix_fmt yuv420p10le -c:v libx264 -profile:v high10 -threads 1 \
        -x264-params 'ref=8:bframes=3:b-adapt=0:direct=temporal:cqm=jvt:keyint=32:scenecut=0' \
        "$tmp/high10-cropped.mp4"
    compare10 "$tmp/high10-cropped.mp4" 398x258 32
else
    echo "Skipping H.264 High 10 fixtures (hardware does not advertise VAProfileH264High10)" >&2
fi

# FFmpeg 8.1's H.264 VA-API decoder does not expose 4:2:2 profiles, so these
# use the direct VA-API client. It covers progressive single-slice I/P only.
if supports_profile VAProfileH264High422 "${NV_TEST_HIGH_422:-}"; then
    for depth in 8 10; do
        if [[ $depth == 8 ]]; then
            pix_fmt=yuv422p
            format=p208
        else
            pix_fmt=yuv422p10le
            format=p210
        fi
        ffmpeg -nostdin -v error -xerror -f lavfi -i testsrc2=size=640x360:rate=24 \
            -frames:v 4 -pix_fmt "$pix_fmt" -c:v libx264 -profile:v high422 -threads 1 \
            -x264-params 'bframes=0:ref=1:slices=1:keyint=4:min-keyint=4:scenecut=0' \
            "$tmp/high422-$depth.h264"
        compare422 "$tmp/high422-$depth.h264" 640 360 4 "$format"
    done
else
    echo "Skipping H.264 High 4:2:2 fixtures (hardware does not advertise VAProfileH264High422)" >&2
fi

# PAFF mixes frame and field pictures. Keep the original conformance
# streams in the build tree so rerunning the suite works offline.
check_stream CAMP_MOT_MBAFF_L30.26l 720x480 30 8b53b14b28c52dc0b9c5a61ad3bf9e38a857750233873868ea336cfe48cc7161
check_stream CAMP_MOT_MBAFF_L31.26l 720x480 30 ecf283ed5c6b60a80fcabbf33f8c8b107eadd991890a3e44fd22bad3e88f5889
check_stream Sharp_MP_Field_1_B.jvt 720x480 15 19f22b627c6da7d075efc552c0b0d04429375f4ac7317b357175684d7c91ca19
check_stream Sharp_MP_Field_2_B.jvt 720x480 15 0800f039c62966dfe89c07c0e3a0f250918e0a7d7a6731f267b9cb3031e41470
check_stream Sharp_MP_Field_3_B.jvt 720x480 15 27e7e304c8298481270087b67c22e2ed8abd07d406b63c061e85ae50b1f570e6
check_stream Sharp_MP_PAFF_1r2.jvt 720x480 15 541df810a033d64a2706d25cc335b80d562041af586f3f622d2d1d79566bd588
check_stream Sharp_MP_PAFF_2.jvt 720x480 15 930856ab505cff7680353601c02b0fbf4e55800974065f7e90cebb9d8adf58cb
check_stream camp_mot_mbaff0_full.26l 720x480 30 9c6ba659900a635da5a93e0bb68325fdea77db90ec8fcb4b19d9a54cad6e539e
check_stream cvmp_mot_mbaff0_full_B.26l 720x480 30 91d8e29a16e7cab22797d384dbdbd30643e4f8284866c3a81e2aabdb45f5c97b
check_stream slice2_field_aurora4.264 352x288 50 e38d4b7812401babc5f413dda83bc666cfeac9501d07f586eb950d2fbd7f2777
check_stream twofields_packet.mp4 1920x1080 147 96033a51958f07033a3742ba63b05931ac61f125433d863df8431a846a764843 https://fate-suite.ffmpeg.org/h264

# Check the expected cadence as well as equality between decoders.
# Sharp alternates a bottom-first pair and a frame, ending on a pair.
bottom_first() {
    local output="$tmp/$1-bff.h264"
    python3 tests/gen-h264-bff.py "$samples/$1" "$output"
    for ((i = 0; i < $3; ++i)); do
        if [[ ${4:-} == mixed ]] && ((i % 2)); then
            echo P
        else
            echo BT
        fi
    done >"$tmp/bff.expected"
    compare "$output" "$2" "$3" "$tmp/bff.expected"
}

bottom_first Sharp_MP_PAFF_1r2.jvt 720x480 15 mixed
bottom_first Sharp_MP_PAFF_2.jvt 720x480 15 mixed
bottom_first slice2_field_aurora4.264 352x288 50
bottom_first twofields_packet.mp4 1920x1080 147

# Weave adjacent 50 Hz testsrc2 samples before encoding. This gives
# x264 actual motion between fields in both display orders.
for order in top bottom; do
    ffmpeg -nostdin -v error -f lavfi \
        -i "testsrc2=size=640x360:rate=50,tinterlace=mode=interleave_$order" \
        -frames:v 48 -c:v libx264 -threads 1 \
        -x264-params "${order:0:1}ff=1:ref=4:bframes=3:b-adapt=0:slices=3" "$tmp/$order.mp4"
    compare "$tmp/$order.mp4" 640x360 48
done
