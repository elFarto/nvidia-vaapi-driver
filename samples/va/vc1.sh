fate_url=https://fate-suite.ffmpeg.org/vc1
check_stream SA00040.vc1 176x144 15 898035e63cfe0ddb1cc2c8749d7dafdfcc1b12fe5dac7e5b65941e6c4e41c860
check_stream SA00050.vc1 320x240 30 29cf8bebc87be73a1b7a6169aff4c1c36d8891a20c200da7676560fefe3e461c
check_stream SA10091.vc1 720x480 30 c60a0da89873b40d7e436f1c29757c6cc71f3c51f2ac2ea8c6bd023762c94b6c
check_stream SA20021.vc1 704x480 60 99098ebb84a71b3a62d48988d79169843d73dbfd12c620961ab5f1973a9f1b05
python3 tests/gen-vc1-b.py "$samples/SA00050.vc1" "$tmp/b-bi.vc1"
compare "$tmp/b-bi.vc1" 320x240 72

check_stream SA10143.vc1 720x480 30 5d4a5dff66ca45f32331810fc7f845ab0600850a0ee97d05db32572bb588222e
check_stream ilaced_twomv.vc1 1920x1080 13 8052c6f2514d7b9e0e6322b4cde440a590cbf6c7e97487336eafa4145ba74d30
python3 tests/gen-vc1-interlace.py "$samples" "$tmp"
compare "$tmp/bff.vc1" 720x480 30 "$tmp/bff.expected"
compare "$tmp/field-bi.vc1" 720x480 30 "$tmp/field-bi.expected"
compare "$tmp/frame-bi.vc1" 1920x1080 13 "$tmp/frame-bi.expected"
compare "$tmp/field-ii.vc1" 720x480 30 "$tmp/field-ii.expected"
compare "$tmp/field-pi.vc1" 720x480 30 "$tmp/field-pi.expected"
compare "$tmp/mixed-bff.vc1" 1920x1080 13 "$tmp/mixed-bff.expected"

wmv9=https://samples.ffmpeg.org/V-codecs/WMV9/sb_wmv9_samples
check_stream sb-spl-q80.avi 640x480 192 657b76edb37f795c0720ebc11d6fdf1edfd5cde4ff45783fbee3f897816de040 "$wmv9"
check_stream sb-main-q80.avi 640x480 192 3e31d7e5e2fd134648aad6b6856139447875b998f325abfaed27511e0b83e633 "$wmv9"
check_stream SMM0015.rcv 720x576 25 67baabd762ed35f70cd70c492e83e8744d068a5a567d9b19cc509851bf9f1d44

# FFmpeg 8.1 parses the flags but omits the display transform. Decode the
# original source in software and apply ST 421 sections 6.2.15.1 and 6.2.16.1
# once, after prediction. This also works if FFmpeg later adds native support.
range_test() {
    local input=$1
    if [[ $input != */* ]]; then
        input="$samples/$input.vc1"
    fi
    local name=${input##*/}
    name=${name%.vc1}
    local mapped="$tmp/$name-y$4-uv$5.vc1" y=val uv=val
    python3 tests/gen-vc1-range.py "$input" "$mapped" "$4" "$5"
    if [[ $4 != - ]]; then y="floor(((val-128)*($4+9)+4)/8)+128"; fi
    if [[ $5 != - ]]; then uv="floor(((val-128)*($5+9)+4)/8)+128"; fi
    compare "$mapped" "$2" "$3" "" "$input" "lutyuv=y=$y:u=$uv:v=$uv,format=nv12"
}

for value in {0..7}; do
    range_test SA00050 320x240 30 - "$value"
    range_test SA00050 320x240 30 "$value" -
    range_test SA00050 320x240 30 3 "$value"
done
for value in {0..7}; do
    range_test SA10143 720x480 30 "$value" 6
    if [[ $value != 6 ]]; then
        range_test SA10143 720x480 30 3 "$value"
    fi
done
range_test SA10143 720x480 30 - 0
range_test SA10143 720x480 30 - 7
range_test SA10143 720x480 30 0 4
for input in "$tmp/bff.vc1" "$tmp/field-bi.vc1" "$tmp/field-ii.vc1" \
             "$tmp/field-pi.vc1"; do
    range_test "$input" 720x480 30 3 6
done
range_test "$tmp/field-bi.vc1" 720x480 30 - 7
for input in "$tmp/frame-bi.vc1" "$tmp/mixed-bff.vc1"; do
    range_test "$input" 1920x1080 13 3 6
done
range_test "$tmp/frame-bi.vc1" 1920x1080 13 - 7
range_test ilaced_twomv 1920x1080 13 3 6
range_test ilaced_twomv 1920x1080 13 7 2
range_test ilaced_twomv 1920x1080 13 - 7
