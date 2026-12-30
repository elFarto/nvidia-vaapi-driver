# FFmpeg patches

These two series target different FFmpeg revisions. Apply each in its own
clean FFmpeg source tree. Neither is required to build the VA driver.

## VA-API playback

The [VA-API series](vaapi/) reproduces the experimental FFmpeg 8.1.4 client
tested on an RTX 5070 with NVIDIA 620.85.02 and libva headers providing
`VAProfileH264High422`. These are local experiments for this driver.

1. [Semiplanar formats](vaapi/0001-vaapi-semiplanar-formats.patch) adds
   P208, P210, P212, P410 and P412 to the decoder and hardware frame format
   tables. This patch alone contains the HEVC changes.
2. [H.264 High 4:2:2](vaapi/0002-vaapi-h264-high422.patch) enables VA-API
   selection for 8-bit and 10-bit 4:2:2 and removes the bit-depth offset
   from the initial picture QP for 4:2:2. Apply it after patch 1.

From this repository, set `ffmpeg` to a clean FFmpeg 8.1.4 source directory.

```sh
ffmpeg=/path/to/ffmpeg-8.1.4
for patch in "$PWD"/docs/ffmpeg/vaapi/*.patch; do
    git -C "$ffmpeg" apply "$patch" || exit 1
done
```

Build FFmpeg with VA-API and DRM support. To run the [playback suite](../va-playback.md)
with the local executable, prepend its directory to `PATH`.

```sh
PATH="$ffmpeg:$PATH" meson test -C build/playback-full 'ffmpeg-*-h264-*' 'ffmpeg-*-hevc-*'
```

See the [H.264](../h264-nvdec.md#ffmpeg-814-high-422-playback) and
[HEVC](../hevc-nvdec.md#ffmpeg-814-surface-negotiation) notes for the
failure analysis and output comparisons.

## VC-1 software decoding

The [VC-1 series and verification instructions](vc1/README.md) target
FFmpeg commit `6e7f39589a6f`. These mail-format patches fix Main Profile
motion-vector pullback and P-picture deblocking in the software decoder.
They include FATE reference updates and are independent of VA-API.
