fate_url=https://fate-suite.ffmpeg.org/hevc-conformance
mkdir -p "$samples"

encode() {
    local name=$1 size=$2 frames=$3 pix_fmt=$4 profile=$5 format=$6 params=$7
    ffmpeg -nostdin -v error -xerror -f lavfi -i "testsrc2=size=$size:rate=24" \
        -frames:v "$frames" -an -c:v libx265 -profile:v "$profile" -pix_fmt "$pix_fmt" \
        -x265-params "pools=none:frame-threads=1:log-level=error:$params" \
        -f hevc "$tmp/$name.hevc"
    compare "$tmp/$name.hevc" "$size" "$frames" "$format"
    # Planar and semiplanar outputs use the same encoded input.
    if [[ -n ${8:-} ]]; then
        compare "$tmp/$name.hevc" "$size" "$frames" "$8"
    fi
}

compare "${NV_TEST_MEDIA:-samples/compat}/hevc-ip.hevc" 640x360 12 nv12

# Main profile with B pictures, multiple references and a keyframe boundary.
encode main 640x360 48 yuv420p main nv12 \
    'ref=4:bframes=3:b-adapt=0:keyint=24:min-keyint=24:scenecut=0:weightp=1'

# Non-macroblock dimensions and cropping.
encode odd 398x258 16 yuv420p main nv12 \
    'ref=2:bframes=2:b-adapt=0:keyint=16:min-keyint=16:scenecut=0'

# A wider picture exercises the extended firmware picture setup stride field.
encode wide 1024x576 8 yuv420p main nv12 \
    'ref=2:bframes=2:b-adapt=0:keyint=8:min-keyint=8:scenecut=0'

# Default scaling lists enable the separate IQ matrix path.
encode scaling 640x360 4 yuv420p main nv12 \
    'ref=1:bframes=0:keyint=4:min-keyint=4:scenecut=0:scaling-list=default'

# Field-coded pictures in both field orders.
encode field_tff 640x360 16 yuv420p main nv12 \
    'interlace=1:keyint=16:min-keyint=16:scenecut=0'
encode field_bff 640x360 16 yuv420p main nv12 \
    'interlace=2:keyint=16:min-keyint=16:scenecut=0'

# Extreme dimensions, including both maximum coded axes and small frames.
encode small64 64x64 4 yuv420p main nv12 \
    'ref=1:bframes=0:keyint=4:min-keyint=4:scenecut=0'
encode min144 144x144 4 yuv420p main nv12 \
    'ref=1:bframes=0:keyint=4:min-keyint=4:scenecut=0'
encode wide8192 8192x128 2 yuv420p main nv12 \
    'ref=1:bframes=0:keyint=2:min-keyint=2:scenecut=0'
encode tall8192 128x8192 2 yuv420p main nv12 \
    'ref=1:bframes=0:keyint=2:min-keyint=2:scenecut=0'

# Main-profile conformance streams cover coding tools beyond x265 defaults:
# non-uniform and uniform tile grids, WPP, dependent slice segments, PCM,
# transform skip, conformance-window offsets, long-term references, SAO,
# residual quad-tree depths, coding-unit structures and asymmetric partitions.
check_stream TILES_A_Cisco_2.bit 1920x1080 100 eff78a401ecccc21d995345988f1be60ee76604cf10fa39d421c3e00668a94d6
check_stream TILES_B_Cisco_1.bit 1920x1080 100 d2f65167917e42030db804c60ca7775452445a61930ccee3fa2ad2cd3830a57a
check_stream WPP_A_ericsson_MAIN_2.bit 416x240 48 54d896d9fbdfa0aae15629001105c6ee132c8459e152abb06efc62cead4324ae
check_stream DSLICE_A_HHI_5.bit 1920x1080 50 8398fb23c814a197bba497ad2c6103f81ca8003434fa40ec347d4d0a07c9468a
check_stream ipcm_A_NEC_3.bit 416x240 1 f345fa066789908f6d2995a9d4fc7cee48a466c705857c75378e1d650feae30b
check_stream TSKIP_A_MS_3.bit 1280x720 17 8407a07198b8db84e2fb2aef5c06d2d73f32bd0e4ddf08c5a9455481dcd73141
check_stream CONFWIN_A_Sony_1.bit 416x240 60 688c2684539ffdca60335e7da650da0236f76c20179c844a33395cceaebb1ca3 "" nv12 uncropped
check_stream LTRPSPS_A_Qualcomm_1.bit 416x240 500 8f8e50fa408b7e96e76e6936b380fc34c208271efb8c283b15a42cb1f8c78ae7
check_stream SAO_A_MediaTek_4.bit 416x240 60 88f693ac4aec4dea03cb4bc0cb9d8c98a4023a015905369bb62688064fb58944
check_stream STRUCT_A_Samsung_5.bit 416x240 60 ce7c195b1f2810e2b40f95b4e2b23e9bae4e8576e20dae5ae7900dfbdaf1f5f5
check_stream RQT_A_HHI_4.bit 832x480 2 c07a976943200d97ba9eb0a16a858d2c77fb3fe37410c6c6f956e5960b2f4621
check_stream AMP_D_Hisilicon.bit 1920x1080 100 a0d7fea2136ae47739bab1fa8c760705538a20b35467f34606f4bf9da5019a63

if supports_profile VAProfileHEVCMain10 "${NV_TEST_HIGH_DEPTH:-}"; then
    encode main10 640x360 24 yuv420p10le main10 p010 \
        'ref=3:bframes=3:b-adapt=0:keyint=24:min-keyint=24:scenecut=0'
    if supports_profile VAProfileHEVCMain12; then
        encode main12 640x360 12 yuv420p12le main12 p012 \
            'ref=2:bframes=2:b-adapt=0:keyint=12:min-keyint=12:scenecut=0'
    else
        echo "Skipping HEVC Main 12 fixtures (hardware does not advertise VAProfileHEVCMain12)" >&2
    fi
else
    echo "Skipping HEVC high-bit-depth fixtures (hardware does not advertise VAProfileHEVCMain10)" >&2
fi

if supports_profile VAProfileHEVCMain422_10 "${NV_TEST_HIGH_422:-}"; then
    # The probe interposer maps P208/P210/P212 to the 4:2:2 fourcc names
    # FFmpeg 8.1 knows so the same native EGL pixel checks can run.
    encode main422_8 640x360 16 yuv422p main422-10 p208 \
        'ref=2:bframes=2:b-adapt=0:keyint=16:min-keyint=16:scenecut=0'
    encode main422_10 640x360 24 yuv422p10le main422-10 p210 \
        'ref=3:bframes=3:b-adapt=0:keyint=24:min-keyint=24:scenecut=0'
    # Paired fields and Rext PCM in 10-bit 4:2:2.
    check_stream paired_fields.hevc 1920x540 4 094418f329076bae05a2905ed6126ce7fe303e7656c8e317b934ec08f3ef14be https://fate-suite.ffmpeg.org/hevc p210
    check_stream IPCM_A_RExt_NEC.bit 416x240 1 0e707edd0d6c46427bddff2ded8dafe2420ffe1bc57a81501097d068ae293562 "" p210
    if supports_profile VAProfileHEVCMain422_12; then
        encode main422_12 640x360 12 yuv422p12le main422-12 p212 \
            'ref=2:bframes=2:b-adapt=0:keyint=12:min-keyint=12:scenecut=0'
    else
        echo "Skipping HEVC Main 4:2:2 12 fixtures (hardware does not advertise VAProfileHEVCMain422_12)" >&2
    fi
else
    echo "Skipping HEVC 4:2:2 fixtures (hardware does not advertise VAProfileHEVCMain422_10)" >&2
fi

if supports_profile VAProfileHEVCMain444 "${NV_TEST_MAIN444:-}"; then
    encode main444_8 640x360 24 yuv444p main444-8 444p \
        'ref=3:bframes=3:b-adapt=0:keyint=24:min-keyint=24:scenecut=0' nv24
    encode main444_10 640x360 24 yuv444p10le main444-10 q416-10 \
        'ref=3:bframes=3:b-adapt=0:keyint=24:min-keyint=24:scenecut=0' p410-10
    encode main444_10_odd 398x258 16 yuv444p10le main444-10 p410-10 \
        'ref=2:bframes=2:b-adapt=0:keyint=16:min-keyint=16:scenecut=0' q416-10
    # Rext 4:4:4 with explicit scaling lists and chroma QP extension handling.
    check_stream QMATRIX_A_RExt_Sony_1.bit 1280x720 20 74847e07f3298923da0e9b68b1f861930d227bd5ad83a834a8280cf042a7e78f "" 444p
    if supports_profile VAProfileHEVCMain444_12; then
        encode main444_12 640x360 12 yuv444p12le main444-12 q416-12 \
            'ref=2:bframes=2:b-adapt=0:keyint=12:min-keyint=12:scenecut=0' p412-12
    else
        echo "Skipping HEVC Main 4:4:4 12 fixtures (hardware does not advertise VAProfileHEVCMain444_12)" >&2
    fi
else
    echo "Skipping HEVC 4:4:4 fixtures (hardware does not advertise VAProfileHEVCMain444)" >&2
fi

# Multi-slice pictures are optional because the encoder is hardware-specific.
if ffmpeg -hide_banner -encoders 2>/dev/null | grep hevc_nvenc >/dev/null &&
    ffmpeg -nostdin -v error -xerror -f lavfi -i testsrc2=size=640x360:rate=24 \
        -frames:v 8 -an -c:v hevc_nvenc -profile:v main -pix_fmt yuv420p \
        -slices 4 -forced-idr 1 -f hevc "$tmp/slices.hevc" 2>/dev/null; then
    compare "$tmp/slices.hevc" 640x360 8 nv12
else
    echo "Skipping HEVC multi-slice fixture (hevc_nvenc unavailable or failed)" >&2
fi
