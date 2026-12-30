# Decoder capability bits and surface limits

The Linux x86-64 CUVID and VDPAU libraries examined here use the RM NVDEC
capability bytes to filter codec support. The size decisions below use
separate class flags, chip IDs and codec constants. No field in the eight
bytes was observed to encode a maximum width or height.

Three limits matter independently.

* VDPAU queries the maximum dimensions of a video surface for a chroma type.
  [NVIDIA's R470 documentation](https://download.nvidia.com/XFree86/Linux-x86_64/470.256.02/README/vdpausupport.html)
  lists video surfaces and decoder profiles separately.
* CUVID reports coded picture dimensions for a codec, chroma format and
  bit depth. VDPAU has a separate decoder profile query.
* A picture also has a macroblock count limit. Check this independently
  of the two dimensions, as in the [NVDEC programming guide](https://docs.nvidia.com/video-technologies/video-codec-sdk/13.0/nvdec-video-decoder-api-prog-guide/index.html).
  For example, a 2048×2048 picture contains 16,384 16×16 blocks and
  exceeds an 8192-block limit even when both dimension checks pass.

## VDPAU video surfaces

In libvdpau_nvidia 470.256.02, GPU initialization combines the architecture
and implementation from MC_GET_ARCH_INFO with bitwise OR at 0x33f70.
After the BSP query the branches at 0x343bd and 0x344c6 set a single
16-bit limit at GPU+0x62. The helper at 0x3b360 returns it for both axes.

```c
uint32_t chip = architecture | implementation;
uint32_t max_surface_dimension = chip > 0x131 ? 8192 : 4096;
```

This predicts 4096 for GK104 (0xe4) and GP100 (0x130), and 8192 for GP106
(0x136). The comparison is specific to this library. It does not compare
NVDEC class numbers. The adjacent fields at +0x64 and +0x68 change at
0x130 and do not supply the video surface dimensions.

In 620.85.02 the initialization at 0x2c1b0 stores 0x80002000 at GPU+0x66.
The video surface query at 0xa520 calls 0x32cd0, which reads only the low
16 bits for both axes. That gives 8192 on this path. The upper half of
the store is a different field. The decoder query at 0x9ec0 uses separate
profile limits.

## CUVID coded picture limits

These are branches in libnvcuvid for 4:2:0, subject to support checks.
Square limits below give one axis in pixels. The class groupings come
from tracing class IDs into the library's internal flags. The flag values
are private to each build and distinct from the RM bytes.

| Library | Decoder classes | H.264 | HEVC and VP9 | AV1 |
|---|---|---:|---|---:|
| 470.256.02 | GK104 split path | 4096 | unavailable | unavailable |
| 470.256.02 | B6B0 | 4096 | 4096, 36,864 blocks | unavailable |
| 470.256.02 | C1B0 | 4096 | 4096, 65,536 blocks | unavailable |
| 470.256.02 | C2B0, C3B0, C4B0, C6B0 | 4096 | 8192, 262,144 blocks | unavailable |
| 470.256.02 | C7B0 | 4096 | 8192, 262,144 blocks | 8192 |
| 620.85.02 | C4B0, C6B0, B8B0 | 4096 | 8192, 262,144 blocks | unavailable |
| 620.85.02 | C7B0, C9B0 | 4096 | 8192, 262,144 blocks | 8192 |
| 620.85.02 | CDB0, CEB0, CFB0, D1B0, D2B0 | 8192 | 8192, 262,144 blocks | 8192 |

* R470 builds flags around 0x16c3a–0x1702f. The codec switch at 0x14aa3
  distinguishes B6B0 (0x1000), C1B0 (0x2000) and the 0xfc000 group.
  B6B0's 36,864 blocks allow 4096×2304 but exclude 4096×4096. C1B0
  takes the same width and height with a larger area budget.
* R620 builds flags at 0x30c5f–0x31463. The codec switch at 0x2c430 uses
  0x1ff80000 for AV1. H.264 at 0x2c600–0x2c6ec tests 0x1fe00000 for
  8192 and 262,144 blocks versus 4096 and 65,536. The same test selects
  the extended H.264 chroma and depth checks. The class numbers themselves
  do not form a reliable ordering.
* Both CUVID builds report MPEG-1/2 at 4080×4080 with 65,280 blocks.
  MPEG-4 Part 2 and VC-1 report 2032×2032 on R470 and 2048×2048 on R620,
  both with 8192 blocks. VP8 has a 4096×4096 limit where supported.

## RM filter bits

Byte indices are zero based, in the order printed by `rmtrace-info`.
R470 unpacks the table at 0x2fb44 in libnvcuvid. R620 does so per NVDEC
instance at 0x4ffe2–0x500a2, then dispatches codec checks at 0x2c270.

| Byte and mask | Observed use |
|---|---|
| 0 & 0x01 | Enables the byte 4 feature tests. A zero table still permits legacy decode. |
| 1 & 0x01 | Disables HEVC. |
| 2 & 0x01 | Disables H.264. |
| 4 & 0x04 | VP8 availability on the R470 0xfc000 path and R620 per-engine filter. R470 has an older class path that skips this test. |
| 4 & 0x10 | High-bit-depth VP9, also used for VDPAU VP9 profile 2. |
| 3 & 0x01 | R620 CUVID AV1 disable flag for the 0x1ff00000 class group, including C9B0 and CFB0. |
| 3 & 0x02 | R620 CUVID VP9 disable flag for that same group. When set it also suppresses the high-depth flag. |

R620 treats byte 0 bit 0 clear as VP9 disabled in this per-instance
filter. The AV1 flag is read separately. VDPAU builds a different profile
mask at 0x34859 on R470 and 0x2c447 on R620. Both inspect bytes 1 and 2
and the byte 0/4 VP9 high-depth pair. Both add the AV1 mask bit for a
combined chip ID above 0x170. A mask bit alone does not establish that a
profile passes every public API check. No size interpretation was found
for the trailing bytes of the GP106 report.

## Checks and implications for VA

* On an RTX 5070 (CFB0, 620.85.02), the live NVDEC table was
  `01 00 00 00 16 00 00 00`. CUVID returned 8192×8192 and 262,144
  blocks for H.264 8/10-bit 4:2:0. VDPAU returned 8192×8192 for video
  surfaces but 4096×4096 and 65,536 blocks for H.264 High. VDPAU also
  returned 4096×4096 for MPEG-2 Main and 2048×2048 with 8190 blocks
  for VC-1 Advanced.
* Archived RTX 3090 and 3060 Ti (C7B0) and 4080 Super (C9B0) RM reports
  contain the same eight bytes as the 5070. CUVID's H.264 class test
  distinguishes them. The RTX 5080 report even has two CFB0 instances
  with different byte 4 values, 0x16 and 0x36.
* On a GTX 760 (95B1, 470.256.02), all eight bytes were zero. CUVID
  returned 4096×4096 for H.264 and 4080×4080 for MPEG-2. R470 VDPAU's
  decoder routine at 0x23160 instead predicts 4032×4080 and 4032×4048.
  On the GTX 1060 (C2B0), RM returned `01 00 00 00 01 12 df ba`.
  CUDA context creation returned 999 on that GPU. The remote NVIDIA
  VDPAU device could not be opened. Those limits are static findings.

## Driver policy

[Class descriptors](../src/va/nvdec/classes.c) set the allocation ceiling
to 4096 for 95B1 and C1B0 and 8192 for the remaining supported classes.
The C1B0 limit is inferred from the R470 library, with no hardware run.
[Codec limits](../src/va/rm/decode_caps.c) are resolved for the selected
decoder class, then filtered by its engine's RM bytes. A missing class
fails selection. A disabled codec cannot be re-enabled by the VA frontend.

The driver keeps the smaller VDPAU bounds for the split decoder's MPEG-2
and H.264 paths. It uses 8190 blocks for VC-1 and 8192 for MPEG-4 Part 2,
including H.263. Both allow up to 2048 pixels on either axis. C1B0 limits
HEVC and VP9 to 4096 and VP9 to 8 bits. C2B0 allows 8192 for both codecs.
C7B0 and C9B0 support AV1 but retain 4096 and 8-bit 4:2:0 for H.264.
CFB0 supports [H.264 at 8192](h264-nvdec.md#8k-h264-on-cfb0).

[Libva](https://github.com/intel/libva/blob/master/va/va.h) exposes
`VAConfigAttribMaxPictureWidth` and `VAConfigAttribMaxPictureHeight` for
coded dimensions. It has no standard decode attribute for macroblocks
per picture. Context creation and picture submission both enforce
`ceil(width / 16) * ceil(height / 16) <= max_mbs` and return
`VA_STATUS_ERROR_RESOLUTION_NOT_SUPPORTED` on overflow. The calculation
uses coded dimensions, excluding pitch, allocation padding and crop offsets.
[VA surface attributes](../src/va/va/surface.c) report the separate class
allocation limit. A valid surface can exceed a codec's picture limits.
