# FFmpeg VC-1 Main Profile fixes

The two mail-format patches target FFmpeg
[`6e7f39589a6f`](https://github.com/FFmpeg/FFmpeg/commit/6e7f39589a6f2407bd30dc6aea6a7509143a50b9).
Apply them in order. Each carries its own FATE reference update.

| Patch | SMPTE ST 421:2013 | Regression test |
| --- | --- | --- |
| 1. Co-located motion vectors | [§8.4.5.4, Figure 68](https://pub.smpte.org/doc/st421/20131008-pub/st0421-2013.pdf#page=191) | `fate-vc1test_smm0005` changes seven B pictures out of 24 |
| 2. P-picture deblocking | [§8.6.4.1, exceptions 1–4](https://pub.smpte.org/doc/st421/20131008-pub/st0421-2013.pdf#page=206) and [§8.3.6.5, Figure 62](https://pub.smpte.org/doc/st421/20131008-pub/st0421-2013.pdf#page=182) | `fate-wmv3-drm-dec` changes 119 of 129 pictures |

The first patch implements pullback before scaling. The second uses the same
helper for range-limited chroma motion vectors and corrects edge selection
without changing the pixel filter. Both changes are specific to Main Profile.

## Apply and test

From a clean FFmpeg checkout, set `series` to the absolute path of this
directory and `samples` to your FFmpeg FATE sample root.

```sh
git am "$series"/000*.patch
./configure --samples="$samples"
make -j8
make -j8 fate-vc1 fate-wmv3-drm
"$series/verify.sh" ./ffmpeg "$samples/vc1"
```

The FATE targets use files in `vc1/`, `isom/` and `wmv8/`. The separate
verification script fetches missing public clips into its second argument,
checks their SHA-256 digests and compares the decoded NV12 byte stream in
display order with digests of RTX 5070 EGL readbacks. Use a separate cache
directory instead of `$samples/vc1` to keep the FATE tree unchanged.
No GPU is required to run the script.

| Sample | Displayed frames |
| --- | ---: |
| SMM0005.rcv | 24 |
| bloodyback.wmv | 1,769 |
| guitar.wmv | 4,886 |

FFmpeg reports a zero frame rate and a demux error at EOF for SMM0005.
The expected digest covers all 24 pictures. The DRM sample can also log a
damaged packet during decode. All 129 frames requested by the FATE test
were compared through EGL. The three BI pictures in bloodyback use the
direct VA/EGL output, which agrees with software and differs from CUVID.

See the [experiment notes](../../vc1-nvdec.md#main-profile-conformance-check)
for the controls and coverage limits. Neither the mixed intra/inter AC
special case nor chroma range clipping was isolated by these fixtures.

## Submission

Only the two patches belong in FFmpeg. The script and these notes are
supplementary. Review the author identity and add your own sign-off if you
can certify the changes. The patches do not claim a sign-off.
