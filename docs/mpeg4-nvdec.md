# Direct MPEG-4 Part 2 decode and EGL import

The former compatibility suite decoded two generated 640×360 progressive 8-bit
4:2:0 elementary streams: a Simple Profile fixture with one I-VOP and 11
P-VOPs, and an Advanced Simple Profile fixture with two I-VOPs, four P-VOPs
and ten B-VOPs. The compatibility executable has been removed. The fixtures
remain in `build/tests/fixtures` and the VA hardware check uses the broader set
described under [Verification](#verification).

```sh
meson setup --reconfigure build -Dtest_groups=regression
meson test -C build --suite regression-mpeg4
```

`meson compile -C build vdpau-references` still generates the fixtures
and historical VDPAU references on a working VDPAU display.

## Pascal and Blackwell traces

The VDPAU archives list the two streams in opposite orders. Matching by filename and picture index gives 12 Simple and 16 Advanced Simple picture pairs. Every NVDEC method sequence matched. All 28 pairs of 4096-byte setup capture windows were byte-identical. The public `nvdec_mpeg4_pic_s` occupies 368 bytes. The window also includes the beginning of the compressed stream at `+0x600`.

| VDPAU setting | GTX 1060 / 580.196.11 | RTX 5070 / 615.78.08 |
|---|---|---|
| FIFO / decoder | C06F / C2B0 | CA6F / CFB0 |
| Application / watchdog | 4 / `0x0effffff` | Same |
| Control / execute | `0x2044` / 0 | Same |
| Host acquire | 5 words ending in `0x1001` | 6 words ending in `0x1000` |
| Picture including acquire and both releases | 45 words | 46 words |
| Slot / completion release | 1 / `0x101` | Same |
| Native NV12 modifier for both planes | `0x03000000004fe011` | `0x0300000000606011` |

Both captures use the same reference relationships. The Advanced Simple sequence in decode order was `IPBBPBBPBBIBBPBB`. Every B-VOP bound the older reference at slot 1 and the newer reference at slot 2. Each slot used the same base for its luma and chroma methods. The direct test waits for each submission and checks that the number of displayed frames equals the number submitted after the last reference is presented.

## Submission and references

1. Bind the profile’s C2B0 or CFB0 decoder to the channel and select MPEG-4 application 4 and codec type 4. Set the macroblock timer and error concealment bits seen in the VDPAU capture. GStreamer parses VOL and VOP headers for dimensions, time increments, rounding and motion-vector range. NVDEC reads the original start-coded packet, including any headers preceding the VOP. Use one slice and append the 16 zero bytes included in the captured stream length. [NVDEC methods](../open-gpu-doc/classes/video/clc9b0.h) · [MPEG-4 descriptor](../open-gpu-doc/classes/video/nvdec_drv.h#L1213)
2. Bind the descriptor and bitstream along with picture scratch, history, colocated motion-vector storage and firmware status. The 640×360 capture used `0x400` bytes of picture scratch and `0x7800` bytes of history. The implementation reserves `0x2d400` bytes after the colocated binding, the interval to the first surface in the trace.
3. Bind destinations to surface index 0. For a P-VOP, bind the most recent reference at index 1. For a B-VOP, bind the past reference at index 1 and future reference at index 2. Compute `trd` from the reference timestamps and `trb` from the past reference to the B timestamp. Use both entries of each array for these progressive B-VOPs, as in the capture.
4. Retain two references and reuse the third slot for B-VOPs. Present those B-VOPs immediately after decode. A new reference makes the previous pending reference ready for display. Present the final pending reference at end of stream. The decoder waits for the NVDEC fence before each status check. It accepts CFB0 status 8 for B-VOPs only when the expected 920 macroblocks decoded, the error macroblock count is zero, and the slice-header status is zero. The accepted B-VOPs matched the VDPAU reference.

## NV12 layout and results

The direct path selects KBL and two GOBs per block, with current and reference layout fields set to zero. Bind luma and chroma methods to the same surface base and set the chroma offset in the descriptor. Export each displayed allocation through DRM PRIME and import as NV12 with the device-specific modifier above, a 640-byte pitch per plane and UV at `0x3c000`. The exact same VRAM serves as the reconstruction, reference and EGL image. [DRM export](../src/va/drm/dmabuf.c) · [EGL comparison](../tests/va_mpeg2_egl.c)

Both GPUs matched their own VDPAU references with zero differing RGB pixels in all 28 frames. The Simple fixture used two EGL imports and Advanced Simple used three. The NV12 reference files from the two machines matched byte for byte. On the GTX 1060, VDPAU also produced identical NV12 bytes from `DX50` and `XVID` AVI remuxes of the Advanced Simple stream. Those remuxes preserve the elementary stream and do not exercise packed DivX syntax. The FFmpeg software reference uses its Xvid IDCT. Both fixtures had a maximum rendered RGB channel delta of 6 against software with a limit of 8. A separate Advanced Simple encode at quantizer 4 matched VDPAU exactly but showed isolated larger differences against software on B-VOPs. The software tolerance is specific to the generated regression streams.

The implemented subset covers coded rectangular I/P/B VOPs with H.263 quantization. DivX 4/5 streams can use this elementary path when they meet those constraints. Packed bitstreams, uncoded VOPs, short headers, quarter-pel, interlacing, custom matrices and legacy DivX 3/MS MPEG-4 require separate coverage.

## Kepler on R470

The [GTX 760 trace](rm-tracer.md#gtx-760-trace-on-r470) uses the split MSVLD/MSPDEC engines for the same Simple and Advanced Simple fixtures. The [Kepler path](../src/va/nvdec/mpeg4_mspdec.c) submits the compact MSVLD BSP header with macroblock-padded dimensions and the MSPDEC descriptor at method `0x710`. MSVLD uses setup methods `0xe00` through `0xe14` with a `0xe1200`-byte ring and a `0x400`-byte bucket. MSPDEC uses the shared `0x700`/`0x710`/`0x714`/`0x718`/`0x71c`/`0x720`/`0x724` sequence and binds destination, forward and backward surfaces at `0x72c`, `0x730` and `0x734`.

The compact descriptor maps the public fields directly: strides and plane offsets, `trd`/`trb`, motion-vector range, rounding, picture type and flags. The trace also supplies the constant `+0x2c = 0x5a000` and `+0x30 = 0x2d0` words, named `unknown1` and `unknown2` until their meaning is established. The path shares the three-surface display-order comparison with the modern decoder and waits before comparing surfaces. On the GTX 760 with R470.256.02, the I/P fixture matched VDPAU exactly. The I/P/B fixture differed by one NV12 byte with an absolute delta of 3 across 16 frames. This occurred with both the original segmented and corrected contiguous MSVLD stream descriptors. Both fixtures passed the standard FFmpeg comparison.

### GTX 760 block displacement and ghosting

In the 2026-12-30 VA regression with FFmpeg 9.0.3 and driver 470.256.02,
the 16-frame `mpeg4-ipb.m4v` clip looked mostly correct during playback,
but scattered blocks appeared displaced and some frames showed ghosting
from other frames. The cause is unknown. This is a larger discrepancy
than the earlier one-byte difference above.

The GTX 760 produced identical NV12 bytes on all three presentation routes
(GTX 760, GTX 1060 and Intel HD 4600) with both `110f7f5` and `8860446`.
Against RTX 5070 VDPAU on the same bitstream, 325,726 samples exceeded
the allowed delta of 3, with a peak of 233. The GTX 1060 matched VDPAU
exactly. The first FFmpeg Xvid IDCT mismatch was on frame 1, luma byte
194 (expected 145, got 149).

Reproduce with the Meson `compat-mpeg4-ipb-egl` test on the GTX 760.
The failing input had SHA-256
`fdf10d45464a0b5017bf9d5619c6d0e856012303cbaed4ef7dea972ba0eeb316`.

## VA-API on NVDEC and MSPDEC

The [VA frontend](../src/va/va/decode/mpeg4.c) accepts Simple and Advanced Simple I/P/B pictures. Each picture has one logical VA slice, which can arrive in fragments and contain multiple resynchronization packets. FFmpeg starts the slice at the byte containing the first macroblock. The frontend reconstructs a VOP start code and header, choosing the unary time-base length to land on the supplied macroblock bit offset. Only the byte shared by header and payload needs merging. The VA TRB and TRD values supply direct prediction timing. FFmpeg handles display order.

The [NVDEC backend](../src/va/nvdec/mpeg4_nvdec.c) keeps co-located data in decoder-owned VRAM across bitstream reallocations. It reserves three history units per macroblock column and budgets 256 bytes per macroblock with an even row count for co-located data. This is a conservative allocation, and the minimum has not been established. Native presentation shares the NV12 reconstruction allocation. Both MPEG-4 backends submit asynchronously: the input mapping is job-owned, the auxiliary allocation holding scratch, history and co-located data is pinned by each job, and the NVDEC or MSPDEC reconstruction channel consumes submissions in order. No host worker is needed because the host does not update those auxiliary buffers.

The [Kepler backend](../src/va/nvdec/mpeg4_mspdec.c) shares the [compact descriptors](../src/common/msvld_mpeg4.h) through `src/common`. The split path uses a 1024-byte MSVLD bucket and separate MSPDEC history. The co-located allocation uses 192 bytes per macroblock with an even row count, rounded up to 256 bytes, following R470 libnvcuvid at 0x1dc10. The two unknown descriptor fields are set to twice that aligned size in bytes and the size in 256-byte units, respectively. These formulas reproduce the 640×360 trace and passed the other tested sizes. Their exact meanings remain uncertain. MSPPP weaves the reconstructed fields into block-linear NV12 on the same GPU or pitch-linear NV12 for linear destinations. Neither backend deinterlaces the picture.

Both paths accept MPEG quantization and convert VA matrices from zigzag to raster order. The context retains each matrix after a successful submission. The VOP header includes field order and alternate scan when interlaced. The reconstructed header and firmware descriptor both use the original picture type, as seen in the R620 CUVID trace.

### Partitioned MPEG-4 and H.263 Baseline

The [packet repacker](../src/va/va/decode/mpeg4_packet.c) runs on the CPU only for these compressed inputs. Both backends receive ordinary MPEG-4 video packets. Motion compensation, inverse transforms, reconstruction and presentation still run on the GPU.

* For partitioned I/P pictures the frontend records the bit ranges for each macroblock in the first two partitions. It merges motion, coded block patterns, quantizer changes and DC values with the corresponding texture data. It rebuilds stuffing at resynchronization boundaries. B pictures use the ordinary path.
* For reversible VLC the frontend reads run, level, sign and last flags, including the reverse escape marker, and writes MPEG-4 escape mode 3. This supports forward decoding of intact packets. The [fixture generator](../tests/gen-mpeg4-rvlc.py) exercises intra and inter tables, non-final coefficients and escapes.
* For short headers the frontend accepts the five standard H.263 Baseline sizes. It translates absolute DC to predicted DC, converts AC codewords and turns group-of-block headers into video packet headers. Raw short-header submissions on the 5070 returned status 8 and a flat image. The translated packets use the standard MPEG-4 firmware path. H.263 escape levels outside the signed byte range (the `-128` marker followed by 5 low bits and a signed 6-bit high part) are converted to MPEG-4 escape mode 3 as well. H.263 Baseline has no advanced prediction or PB frames; the frontend rejects `obmc_disable = 0`, B pictures and unsupported sizes.

### Prediction modes, rounding and damaged streams

The [MPEG-4/H.263 generator](../samples/va/mpeg4.py) and [tools check](../tests/check-va-mpeg4-tools.sh) cover individual prediction tools, both MPEG-4 rounding modes, high-quantizer H.263 rounding and damaged packets. The generator verifies the syntax it creates by parsing VOL/VOP fields and by reading FFmpeg's debug picture and macroblock counts. The tools check compares the decoded VA planes through EGL and exercises damaged packets with separate decodes.

| Fixture | Parsed syntax exercised |
|---|---|
| `acpred` | I/P/B stream with 278 AC-predicted macroblocks |
| `fourmv` | I/P/B stream with 229 four-vector macroblocks |
| `qpel` | Quarter-pel VOL header on every picture |
| `combined` | AC prediction (301 macroblocks), four-vector prediction (210 macroblocks) and quarter-pel in one stream |
| `partitioned-tools` | Data-partitioned VOL with AC prediction, four-vector prediction and quarter-pel; the encoder also requests MPEG quantization and resync packets |
| `round0`, `round1` | The same 16-picture quarter-pel stream with all P-VOP `vop_rounding_type` bits rewritten to 0 or 1; their software-decoded images differ by up to 5 sample levels |
| `field-tools-tff`, `field-tools-bff` | 16 interlaced pictures with AC prediction (336/366 macroblocks), four-vector prediction (138/182 macroblocks), quarter-pel, interlaced DCT and field motion estimation in both field orders |
| `h263-q9`, `h263-q12`, `h263-q20`, `h263-q31` | Twelve 352×288 H.263 Baseline I/P pictures at each quantizer |
| `h263-q20-gob` | The same QP 20 stream with group-of-block headers |
| `h263-escape` | A 128×96 I picture with extended 11-bit H.263 escape levels 128, -129 and 135 |

On the RTX 5070 (620.85.02), all five progressive fixtures (80 frames), both rounding streams (32 frames) and the escape stream (1 frame) matched software decoding within 3 sample levels. The two interlaced tool streams (32 frames) matched CUVID exactly in both field orders; FFmpeg software differs on their field-predicted B pictures, as described below. All five high-quantizer H.263 streams (60 frames) matched software with peak deltas 4, 4, 4, 5 and 4 respectively. H.263 uses a fixed DC scale of 8 while MPEG-4 selects a scale from 1 to 46 by quantizer, so higher-QP DC values cannot always land exactly on the MPEG-4 reconstruction grid. The round-off is at most half a scale step before IDCT rounding. The tools check allows 5 sample levels for these H.263 fixtures.

Damaged-stream checks run separately from the pixel comparisons:

* Corrupting a non-reference B-VOP or truncating the final VOP of an ordinary 352×288 MPEG-4 stream still produces all 12 frames. The driver leaves firmware error concealment enabled; the damaged display frame differs from FFmpeg software (peak deltas 231 and 225) while the other 11 frames remain within 3 sample levels.
* Truncating or corrupting a packet in a short-header H.263 stream, a data-partitioned stream or the reversible-VLC stream is rejected by the CPU repacker with `VA_STATUS_ERROR_INVALID_PARAMETER`. FFmpeg drops that packet and continues with 11 valid frames. The same truncation is checked at every byte prefix in [the unit test](../tests/va_mpeg4.c), which also verifies that the original compressed input remains unchanged on failure.

### Verification

Run the [EGL check](../tests/check-va-mpeg4.sh) after generating the test samples. It needs Python 3 and FFmpeg with the libxvid encoder.

```sh
meson test -C build --suite regression-mpeg4
meson test -C build regression-mpeg4-tools
# Optional exact comparison of two more field-predicted B streams on a single NVIDIA GPU
NV_TEST_MPEG4_FIELD_B=cuvid meson test -C build --suite regression-mpeg4
```

The default suite checks every visible byte of both EGL-imported planes in display order against single-thread FFmpeg software decoding with `-idct xvid`. The maximum allowed difference is 3 out of 255. Other codecs retain exact comparison by default. All 326 frames passed locally on each of the RTX 5070, GTX 1060 and GTX 760. The asynchronous NVDEC path was rechecked with the full suite on the RTX 5070; the asynchronous MSPDEC path still needs a GTX 760 rerun. The original 266 frames also passed with the 1060 and 760 exporting to one another and to Intel HD 4600.

| Input | Displayed frames |
|---|---:|
| Simple I/P and Advanced Simple I/P/B | 12 + 16 |
| DIVX and DX50 AVI remuxes | 16 each |
| libxvid 352×288 AVI with packed B pictures | 34 |
| Advanced Simple 1920×1080 | 12 |
| MPEG quantization, custom matrices, quarter-pel, resync packets, combined options | 16 each |
| Alternate scan | 16 |
| Top-first and bottom-first I/P with field motion estimation | 16 each |
| Top-first and bottom-first I/P/B with interlaced DCT | 16 each |

The remuxes test FourCC handling. The Xvid test checks for two VOPs in one AVI packet. FFmpeg handles packed-picture reordering before VA submission. VA does not convey a DivX encoder version or its vendor-specific rounding quirks.

| Partitioned MPEG-4 with and without resync packets | 12 each |
| Reversible VLC I/P | 12 |
| H.263 Baseline at QP 4 with and without group-of-block headers | 12 each |

### Remaining differences

* With both field motion estimation and B pictures enabled, the 5070 matched CUVID exactly on 32 additional displayed frames. FFmpeg software differs on some B pictures on all three cards. Use `NV_TEST_MPEG4_FIELD_B=software` to reproduce the first failure. On a separate 640×360 testsrc2 stream with `-flags +ildct+ilme -top 1 -bf 2`, single-thread software had a peak delta of 54 against CUVID. Automatic threading raised it to 216. The source of the residual difference is unresolved. VA supplies one TRB/TRD pair. The driver also uses it for field prediction, which has only been tested with unit timestamp increments.
* A GMC-enabled VOL can contain ordinary I/P/B pictures. Actual sprite VOPs are rejected. A libxvid pan (`testsrc2=size=960x360:rate=25,crop=640:360:8*n:0`, 25 frames, `-gmc 1 -bf 0 -q:v 3`) produced 11 S pictures. On the first S picture, CUVID differed from software by up to 228. No trajectory binding was identified.
* H.263 uses a fixed DC scale of 8. Above QP 4, MPEG-4 uses different scales and converting the DC values can introduce rounding. On the 5070, QP 9, 12 and 20 reached a peak delta of 4 and QP 31 reached 5 against software, above the main suite limit of 3. The tools check allows 5 for those fixtures and verifies that QP 20 with or without GOB headers has the same bounded error.
* The VA-API `VAPictureParameterBufferMPEG4` has no field for H.263 advanced prediction, unrestricted motion vectors or PB frames, and FFmpeg's VA wrapper reports `obmc_disable = 1` for short-header streams. Those optional H.263 modes remain unsupported. OBMC, GMC/S-VOPs, multiple independently submitted video packets and legacy DivX 3 remain unsupported; VA does not convey the descriptor's vendor-specific DivX flags.
* Partitioned streams require progressive pictures with intra DC VLC threshold index zero and no header extension in resync packets. Truncated or malformed short-header, partitioned and RVLC packets are rejected before submission rather than partially concealed by firmware.
