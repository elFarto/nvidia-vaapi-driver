# Direct VC-1 decode and EGL import

The former compatibility suite decoded the first 12 displayed pictures of the
FFmpeg FATE `SA00050.vc1` sample: a 320×240 progressive 8-bit 4:2:0 Advanced
Profile elementary stream with one I picture, six coded P pictures and five
skipped pictures. The current VA-API coverage is under
[VA-API on RTX 5070](#va-api-on-rtx-5070) and [VA-API on GTX 760](#va-api-on-gtx-760).
The compatibility executable has been removed; the fixture remains in
`build/tests/fixtures` for the VA checks. [FFmpeg FATE VC-1 samples](https://fate-suite.ffmpeg.org/vc1/)

```sh
meson setup --reconfigure build -Dtest_groups=regression
meson test -C build --suite regression-vc1
```

The sample target checks the downloaded source by SHA-256, extracts 12
pictures with stream copy and generates the independent pixel reference. Set
`VC1_FATE_SAMPLE` to a local copy of `SA00050.vc1` for offline generation.
Generated media live in `build/tests/fixtures` and are ignored by Git.
`meson compile -C build vdpau-references` still generates the historical VDPAU reference.

## Pascal and Blackwell traces

All 12 pairs of VDPAU setup dumps matched byte for byte. The trace covers 512 bytes from the setup base to the slice table. The in-tree `nvdec_vc1_pic_s` occupies 404 bytes of that region. The two drivers emitted the same NVDEC method sequence on every picture.

| Captured command or layout | GTX 1060 / 580.196.11 | RTX 5070 / 615.78.08 |
|---|---|---|
| FIFO / decoder | C06F / C2B0 | CA6F / CFB0 |
| Application / watchdog | 2 / `0x0fffffff` | Same |
| Control / execute | `0x12092` / 0 | Same |
| Host acquire packet | 5 words, `0x1001` | 6 words, `0x1000` |
| Picture including acquire and releases | 51 words | 52 words |
| NVDEC slot / completion releases | 1 / `0x101` | Same |
| Native NV12 modifier on both planes | `0x03000000004fe011` | `0x0300000000606011` |

The [channel layer](../src/va/rm/channel.c) handles the FIFO differences. The captured GPU addresses vary, but their relationships match. History begins `0x200` bytes after picture scratch and co-located data begins `0x3c00` bytes after history. Slots 0 and 2 and the display methods all point to the current destination. Slot 1 points to the same surface on the I picture and to the preceding reconstruction on each subsequent picture, including skipped pictures. The direct test uses one completion fence per picture and checks firmware status before sampling.

## Submission and surfaces

1. Read Advanced Profile sequence and entry-point start codes. GStreamer parses the unescaped headers for the descriptor and classifies each picture. NVDEC receives the original start-coded picture and parses the compressed syntax itself. The fixture uses a single offset-table entry at zero, and the submission includes the 16-byte zero padding observed in both traces. [Firmware descriptor](../open-gpu-doc/classes/video/nvdec_drv.h#L1013) [Direct VC-1 implementation](../src/va/nvdec/vc1_nvdec.c)
2. Select VC-1 application 2. Bind the picture setup, compressed stream, slice offsets, picture scratch, history, co-located data and status. For each P or skipped picture, bind the preceding reconstruction as the forward reference. The current picture and reference occupy separate slots. The decode fence and firmware status gate presentation. [NVDEC methods](../open-gpu-doc/classes/video/clc9b0.h)
3. Use KBL with two GOBs per block and `output_memory_layout=0` for progressive NV12. The luma and chroma methods receive the same slot base, and the descriptor provides the UV offset. Export both VRAM slots through NVIDIA DRM PRIME and import them as NV12 with the device-specific modifier above, a 320-byte pitch on both planes, and UV at `0x14000`. The synchronous EGL comparison finishes before a slot is reused. [DMA-BUF export](../src/va/drm/dmabuf.c) [EGL comparison](../tests/va_mpeg2_egl.c)

Both GPUs matched their own VDPAU reference on all 12 displayed frames with zero RGB pixel differences. The VDPAU NV12 downloads also matched the software reference byte for byte. The two original VRAM allocations served as decode targets, references and EGL images. The former compatibility tool covered progressive Advanced Profile I/P and skipped pictures; the VA-API sections below cover WMV3 framing, B/BI pictures, interlacing and range remapping.

## Kepler on R470

The [GTX 760 trace](rm-tracer.md#gtx-760-trace-on-r470) runs the same progressive Advanced Profile fixture through MSVLD and MSPDEC. The [Kepler path](../src/va/nvdec/vc1_mspdec.c) submits a 24-byte compact BSP header with coded dimensions and no tile-format flags, followed by the compact MSPDEC descriptor. MSVLD uses setup methods `0x500` through `0x514` with a `0x4c000`-byte ring and a `0x100`-byte bucket. MSPDEC uses the shared `0x700`/`0x710`/`0x714`/`0x718`/`0x71c`/`0x720`/`0x724` sequence. Both reference slots at `0x730` and `0x734` point to the preceding picture; the first I picture binds both to its own destination.

## VA-API on GTX 760

The [Kepler VC-1 backend](../src/va/nvdec/vc1_mspdec.c) shares the
[firmware structs](../src/common/msvld_vc1.h) with the former compatibility
decoder and the [three-engine submission](../src/va/nvdec/mspdec.c)
with MPEG-2. Both VC-1 descriptors need coded pixel dimensions. Rounding
1080 to 1088 in MSPDEC caused prediction differences on the second
displayed frame of `ilaced_twomv.vc1`. Plane strides and field offsets
come from the padded reconstruction allocation.

For R470, let W and H be the coded dimensions in macroblocks, rounded up.
N is W times H rounded to an even number of rows. MSVLD uses a 256-byte
bucket, followed by three 256-byte units per column for MSPDEC. The ring
holds `max(65536, 948*N + 520*H)` bytes rounded up to 256. The word at
MSPDEC descriptor offset `+0x04` is the co-located size in 256-byte units.
It equals `ceil(192*N / 256)`, giving 0xf0 for 320×240 and 0x17e8 for
1920×1080 in CUVID captures. Method `0x71c` binds this persistent allocation.
The two reference slots hold past and future reconstructions for B pictures.

MSPPP applies range mapping as it weaves fields into the presentation
DMA-BUF (block-linear on the same GPU, linear elsewhere). The clean
reconstruction stays available for prediction. No additional display
allocation is needed. For mapped pictures CUVID selects application 2, binds
the MSPDEC descriptor at `0x400` and communication area at `0x73c`, and sets
`0x500` as follows.

| Bits | Meaning |
| --- | --- |
| 1 | Enable UV mapping |
| 2 | Enable Y mapping |
| 6–4 | UV strength |
| 10–8 | Y strength |

For example Y=3 and UV=6 give `0x366`. The block-linear output mode uses
`0x1402` in the low half of `0x700` for same-GPU NVIDIA presentation; linear
output uses `0x1002`. Ordinary field weaving uses application 3 and
`0x1400` for block-linear or `0x1000` for linear output.

On the R470.256.02 test machine, run the following with FFmpeg 8.1.4
and its matching development headers. GPU 1 is the GTX 760. The importer
is selected by render node.

```sh
meson configure build -Dtest_routes=1@130+linear
NV_TEST_VC1_UV_ONLY=1 meson test -C build regression-vc1
```

The same-GPU GTX 760 exports native block-linear NV12 with modifier
`0x03000000004fe011`; other importers use `NV_TEST_LINEAR=1` for linear
DMA-BUFs. Each importer matched 1,538 NV12 frames in display order,
including 806 mapped frames (including the eight UV-only strengths on
SA00050) and 108 display fields. The importers were the GTX 760, Intel HD
4600 and GTX 1060. The mapped references use the software reconstruction
and the ST 421 transform described below.

## VA-API on RTX 5070

The [VA frontend](../src/va/va/decode/vc1.c) accepts progressive Advanced
Profile I, P, B, BI and skipped pictures. It maps VA profile 3 to firmware profile 2,
keeps the escaped picture payload, and supplies one start code per slice.
The frame starts with `00 00 01 0d` and subsequent slices use `00 00 01 0b`.
Offsets include these markers. The VA bitplane buffer contains decoded
flags already present in compressed form in the payload. NVDEC parses them.
The [backend](../src/va/nvdec/vc1_nvdec.c) uses the same control word as the
former compatibility decoder and combined NV12 slot bases, with pitches and field offsets
from the planned allocation. The same VRAM surfaces back prediction,
reconstruction and native EGL export. Both the NVDEC and Kepler MSPDEC
backends submit asynchronously: each job owns its input workspace and pins
the auxiliary allocation holding picture scratch, history and co-located
motion data, while the NVDEC or MSPDEC reconstruction channel executes queued
jobs in order. The host does not update those auxiliary buffers, so no worker
is required. R470 libnvcuvid allocates the 256-byte MSVLD bucket and the
three-units-per-column MSPDEC history as one decoder-lifetime buffer, and
both hold state that survives across pictures. The backend keeps them in the
decoder-owned auxiliary allocation after the co-located data rather than in
per-job input workspaces. Zeroing the MSVLD bucket between the two fields of
an interlaced pair corrupted the woven output. The full
`tests/check-va-vc1.sh` suite passed with asynchronous submission on the
RTX 5070 and GTX 760, including range mapping and interlaced frames.

### Interlaced Advanced Profile

On the RTX 5070 with driver 620.85.02, tracing FFmpeg with CUDA hardware
acceleration through `rmtrace-cuvid.so` gave these counts. Downloading
the CUVID output in NV12 matched FFmpeg software decoding on both originals.

| Stream | Frame submissions | Field submissions | Displayed frames |
| --- | ---: | ---: | ---: |
| [SA10143.vc1](https://fate-suite.ffmpeg.org/vc1/SA10143.vc1), 720×480 | 0 | 60 | 30 |
| [ilaced_twomv.vc1](https://fate-suite.ffmpeg.org/vc1/ilaced_twomv.vc1), 1920×1080 | 7 | 12 | 13 |

CUVID sets the descriptor's sequence `interlace` flag and keeps the full
coded height, stride, history size and control word `0x52052` for each
submission. The parser reads FCM and field order from the compressed
header. CUVID uses layout bytes 1/1/1 for output and both references
even on the progressive traces. The direct driver retains its existing
0/0/0 layout and combined NV12 bases. EGL sees alternating field lines
in both planes with the same modifier as progressive video.

FFmpeg uses VA frame coding modes 0, 1 and 2 for progressive, frame
interlace and field interlace. A frame-coded picture needs one submission.
For a field pair, reconstruct `00 00 01 0d` for the first submission and
`00 00 01 0c` for the second. Both use the same target. Select the active
field from FPTYPE ([ST 421:2013](https://pub.smpte.org/doc/st421/20131008-pub/st0421-2013.pdf),
§9.1.1.42, Table 105). FFmpeg repeats the current type in both positions.
For example, the opening I/P pair in SA10143 arrives as I/I followed by
P/P with no external anchor. CUVID binds all three slots to the target
for both submissions. Later P/P and B/B pairs use the prior anchor and,
for B, the future anchor. Each field returned the full frame macroblock
count in NVDEC status on these samples.

The submit path tracks the first field on the surface. The second must
continue the same decoder sequence, dimensions and reconstruction storage.
A partial pair cannot serve as a separate reference. The test also
flips TFF in each SA10143 frame header to exercise bottom-first decoding.
This synthetic variant covers field order with the same coded payload.

#### Interlaced BI and repeat fields

The [fixture generator](../tests/gen-vc1-interlace.py) produces two additional
temporary streams from the same FATE inputs. Both use alternating two- and
three-field display durations. A repeat uses the first field again and
changes the starting parity of the next picture in display order (ST 421:2013
§I.2.3). The generator maps those flags back to decode order before writing
the stream.

| Generated stream | Coverage | Woven frames | Repeated fields | Display fields |
| --- | --- | ---: | ---: | ---: |
| field-bi.vc1 | Four B/BI, four BI/B and three BI/BI pairs | 30 | 15 | 75 |
| frame-bi.vc1 | Two frame-coded BI pictures in a mixed sequence | 13 | 7 | 33 |
| field-ii.vc1 | Opening field pair changed to FPTYPE I/I | 30 | 0 | 60 |
| field-pi.vc1 | Second anchor pair changed to FPTYPE P/I | 30 | 0 | 60 |
| mixed-bff.vc1 | Bottom-first copy of the mixed frame/field stream | 13 | 0 | 26 |
| bff.vc1 | Bottom-first copy of SA10143 | 30 | 0 | 60 |

For SA10143 the intra field body comes from the opening I/P pair.
Tables 85–87 allow the same syntax for I and BI fields. Each replacement
keeps the B pair's BFRACTION and changes FPTYPE. For ilaced_twomv, Table
82 permits reusing the opening frame's I body with BI PTYPE. Neither
replacement changes the anchor sequence. Together SA10143, field-bi,
field-ii and field-pi exercise all eight FPTYPE values: I/I, I/P, P/I,
P/P, B/B, B/BI, BI/B and BI/BI. mixed-bff toggles TFF in both frame and
field headers without changing picture bodies or references.

The [cadence check](../tests/va_cadence.c) observes frames passed to
FFmpeg's output encoder after filtering. It records interlace, field order
and `repeat_pict` as TB, TBT, BT or BTB. The script compares the software
sequence with the generator's expected order, then compares VA-API after
DRM PRIME mapping with software. Both export modes matched every field
on the RTX 5070 with FFmpeg 8.1.4. EGL independently checks every woven
NV12 frame. A repeat requires no extra decode or surface. These tests
check presentation metadata, not physical scanout timing. The raw stream
timestamps alone were uniform despite the alternating repeat flags.

#### Deinterlacing

The decoded surface preserves both temporal samples for prediction and
export. Present a field pair after the second submission. The DMA-BUF
describes memory layout. The player must retain interlace, field order
and repeat information from its decoded frame metadata. A renderer can
then deinterlace at playback time. A future VA video processing entry
point could take the woven surface and temporal neighbours as inputs and
write progressive output to a separate target, leaving reference pixels
intact. The EGL checks compare the woven samples before any such filter.

### WMV3 framing

Simple and Main use VA sequence profiles 0 and 1 respectively. Both select
NVDEC profile 1. FFmpeg supplies sequence metadata from the container through
the VA picture parameters, including MULTIRES, SYNCMARKER, RANGERED and
MAXBFRAMES. A Main context can also accept Simple sequences.

The R620 CUVID trace for each WMV3 stream shows one raw packet at offset
zero. Preserve the full picture header and payload without scanning for
start codes or appending padding. Set `stream_len` to the packet length,
`prefixStartCode` to `00 00 01 0d` and `explicitEOSPresentFlag` to one.
The 16-byte `eos` field contains two copies of `00 00 01 0a 00 00 00 00`.
Surface binding, workspace sizing and submission use the same backend
as Advanced Profile.

### Workspace measurements

On x86-64 libnvcuvid.so.620.85.02 the sizing code at `0x3ad44–0x3ad8c`
sets picture scratch to 768 bytes, history to 768 bytes per macroblock
column, and co-located data to 192 bytes per macroblock rounded up to
a 256-byte boundary. The macroblock count includes an even number of
rows. The earlier VDPAU capture used 512 bytes of picture scratch.
The following sizes were checked in the running CUVID process before
allocation rounding and against the setup and method traces.

| FATE stream | Coded pixels | History units of 256 bytes | Co-located bytes | Frames matched |
|---|---|---:|---:|---:|
| SA00040 | 176×144 | 33 | 21,248 | 15 |
| SA00050 | 320×240 | 60 | 61,440 | 30 |
| SA10091 | 720×480 | 135 | 259,328 | 30 |
| SA20021 | 704×480 | 132 | 253,440 | 60 |

The driver packs these regions into one decoder-owned VRAM allocation.
It stays mapped across pictures independently of the growable input
mapping. The co-located data must survive until all B pictures using the latest
anchor have finished decoding.

### B and BI pictures

For progressive VC-1 in decode order, one co-located buffer per decoder
suffices. The future anchor in display order has already been decoded when
the client submits a B picture. Its motion vectors supply direct prediction.
The image slots are 0 for the destination, 1 for the past anchor and 2 for
the future anchor. A BI picture is intra-coded and requires no reference
surfaces, even when FFmpeg supplies both IDs. FFmpeg handles presentation
order and the delayed final anchor.

On the 5070, R620 CUVID rotated the two anchor addresses and kept
`SET_COLOC_DATA_OFFSET` at the same address across all 72 submissions.
As a negative control on an earlier version of the fixture, redirecting
only B pictures to an unused co-located region produced a luma mismatch
on the first direct B picture. Keeping the original region through a
B, BI, B group worked. This assumes normal VC-1 decode order. A client
that returns to an older future anchor after decoding a newer one would
need the corresponding saved state.

The [fixture generator](../tests/gen-vc1-b.py) inserts three non-reference
pictures after each coded P in SA00050. Direct B pictures at one quarter
and three quarters bracket either a BI made from the initial I payload
or a B mixing forward, backward and interpolated prediction. The B
macroblocks have no residual. The libva trace contained one I, 14 coded P,
15 skipped, 35 B and seven BI pictures. The generated stream is temporary.

### Advanced Profile range mapping

[ST 421:2013](https://pub.smpte.org/doc/st421/20131008-pub/st0421-2013.pdf)
§§6.2.15.1 and 6.2.16.1 specify separate entry-point transforms for Y
and Cb/Cr. For each enabled component the display sample is
`clip8(128 + (((sample - 128) * (value + 9) + 4) >> 3))`.
An enabled value of zero scales by 9/8. Prediction uses the unscaled
reconstruction. Main Profile range reduction is a separate feature.

On GB205 with R620, CUDA decoding via FFmpeg and `rmtrace-cuvid.so`
showed CUVID enabling [displayPara](../open-gpu-doc/classes/video/nvdec_drv.h#L831)
and binding the display addresses to the same Y and UV addresses as
picture slot 0. With Y=3 and UV=6, descriptor word 0x16c was
`0x000281af` at pitch 320, `0x001201af` for field pictures at pitch 768
and `0x000301af` / `0x001301af` for frames / fields at pitch 1920.
The observed eight-bit OutStride matches the low byte of pitch.
OutputBottom offsets are relative to each plane in 256-byte units.
The CUVID download matched only frame 0 of 30 for SA00050 with Y=3
and UV=6. Reusing scaled samples for prediction would explain the
divergence. This trace alone cannot establish what the firmware reads.

The [VA backend](../src/va/nvdec/vc1_nvdec.c) uses a separate private
NV12 allocation for mapped pictures. NVDEC writes the reference and
display outputs in one submission. The presentation allocation keeps
its normal block-linear modifier, including with split-plane export.
Unmapped pictures retain the original direct path. For a C1B5 linear destination the planner
allocates a separate block-linear display image and copies that image to
presentation. GTX 1060 on R470 passed the mapped suite with both Intel HD 4600 and GTX 760 importers.

For chroma-only mapping, NVDEC enables both display maps to avoid the
firmware's chroma-only completion error. The planner allocates separate
clean reconstruction and mapped display images. After decode, the copy
engine copies the clean luma plane from the reconstruction and the mapped
chroma plane from the display output into the presentation allocation.
This requires a supported copy class; otherwise planning still returns
unsupported. Kepler continues to apply the map in MSPPP directly.

#### Chroma-only status investigation

On the RTX 5070 with 620.85.02, a diagnostic build of rmtrace saved the
first CUVID submission's `SET_NVDEC_STATUS_OFFSET` address and read the
[status buffer](../open-gpu-doc/classes/video/nvdec_drv.h#L254) on subsequent
submissions before that slot was reused. All ten runs submitted the same
13,892 bytes of compressed picture data for SA00050 frame 0.

| Enabled maps | Correct macroblocks | Macroblocks in error | error_status | slice_header_error_code |
| --- | ---: | ---: | ---: | ---: |
| UV only, each value 0–7 | 0 | 300 | 3 | 1 |
| Y only, value 0 | 300 | 0 | 0 | 0 |
| Y=3, UV=6 | 300 | 0 | 0 | 0 |

CUVID returned an image even on the failing submissions. In particular,
the first UV=7 download matched the expected pixels despite the error.
The direct decoder must still check completion status. In one diagnostic
run that inspected failed output with separate destinations, the first
incorrect Y byte was at row 216 of 240.

The direct UV=7 test reproduced the failure even with the same 512-byte
setup window as CUVID, its control word and its aliased display addresses.
Separate display addresses, changing the inactive Y value, and varying
the output stride and field settings also failed. This isolates the
problem to the chroma-only configuration on this stack. The status does
not distinguish a firmware defect from a hardware limitation.

The NVDEC backend originally rejected UV-only mapping during planning
because of this error. It now enables both firmware maps, keeps clean
reconstruction separate from the mapped display image, and composites
the clean luma plane with the mapped chroma plane through the copy
engine. Kepler handles this mode natively in MSPPP. An earlier experiment
exchanged the luma destinations to work around the error, which made
prediction dependent on the presentation layout. The driver keeps
reconstruction planes together.

#### Range mapping regression

FFmpeg 8.1.4 warns that scaling is unsupported. Software decoding the
five traced streams gave the same bytes as their unmodified sources.
The [test](../tests/check-va-vc1.sh) therefore applies the standard's
formula once with FFmpeg's lutyuv filter on the original software decode.
The [generator](../tests/gen-vc1-range.py) rewrites only entry-point flags
and values for the VA input. This avoids double application if FFmpeg
later implements mapping.

| Source | Mapping cases | Matched frames per export mode |
| --- | --- | ---: |
| SA00050 | Y only at strengths 0–7, Y=3 with UV at strengths 0–7, and UV-only at strengths 0–7 | 720 |
| SA10143 | Y at strengths 0–7 with UV=6, Y=3 with UV at strengths 0–5 and 7, Y=0 with UV=4, and UV-only at strengths 0 and 7 | 540 |
| ilaced_twomv | Y=3 UV=6, Y=7 UV=2, and UV-only UV=7 | 39 |
| Generated field and mixed streams | bff, field-bi, field-ii, field-pi, frame-bi and mixed-bff; includes UV-only on field-bi and frame-bi | 189 |

### Hardware regression

Run from the repository root with a configured Meson build directory.

```sh
meson test -C build --suite regression-vc1
NVD_SPLIT_PLANES=1 meson test -C build --suite regression-vc1
meson test -C build regression-vc1-refs
```

The [test](../tests/check-va-vc1.sh) downloads and checksums missing FFmpeg
files in the build directory. Pass a third argument to use an existing
sample directory. For the additional cadence check install matching
libavutil development headers or set `FFMPEG_INCLUDE` to a configured
FFmpeg source directory containing `libavutil/frame.h`. Without headers
the script reports a metadata skip and still checks every pixel.
FFmpeg decodes once in software and once through VA-API.
The test imports both DMA-BUF layers into EGL and reads back the visible
pixels in display order. Only the test performs readback. On the RTX 5070
both modes matched all 2,293 NV12 frames exactly using modifier
`0x0300000000606011`. This includes 1,884 Advanced Profile pictures
(396 original and generated regression frames and 1,488 mapped frames)
and the following 409 WMV3 pictures. The range sweep now includes
chroma-only mapping through the NVDEC composite path, as well as
interlaced I/I, P/I, BI and bottom-first combinations.

| Source | Profile | Size | Displayed frames |
| --- | --- | --- | ---: |
| [sb-spl-q80.avi](https://samples.ffmpeg.org/V-codecs/WMV9/sb_wmv9_samples/sb-spl-q80.avi) | Simple | 640×480 | 192 |
| [sb-main-q80.avi](https://samples.ffmpeg.org/V-codecs/WMV9/sb_wmv9_samples/sb-main-q80.avi) | Main | 640×480 | 192 |
| [SMM0015.rcv](https://fate-suite.ffmpeg.org/vc1/SMM0015.rcv) | Main | 720×576 | 25 |

### Independent reference comparisons

Run `meson test -C build regression-vc1-refs` when a VDPAU
display or CUDA decode is available. It compares VA EGL readbacks with
independent VDPAU and CUVID downloads without applying the software
luma/chroma transform. On the RTX 5070 with driver 620.85.02:

* VDPAU matched exactly all six Advanced Profile FATE originals, the
  generated bff, field-bi, frame-bi, field-ii, field-pi and mixed-bff
  streams, all sixteen progressive SA00050 luma and luma+chroma mapping
  cases, and all 24 frames of SMM0005.
* CUVID matched the same Advanced Profile originals and generated
  combinations except field-bi, whose 11 B-pictures containing BI fields
  differ as recorded above, and matched SMM0005. The three known
  bloodyback BI mismatches and the Main Profile WMV discrepancies remain
  separate from this comparison.
* VDPAU did not match chroma-only or interlaced range-mapped output: its
  download omits the chroma-only transform and loses one field (alternate
  rows are zero) on 480i field pictures. CUVID enables scaled references
  after the first mapped picture and diverges on subsequent frames.
  Those modes therefore retain the software decode plus ST 421 display
  transform reference used by the main suite.

### Additional Main Profile comparisons

Three more streams with B pictures were checked in display order with
normal DMA-BUF export on the same RTX 5070. These remain outside the
passing regression set. Each count requires exact equality on both planes.

| Stream | Frames matching FFmpeg software | Frames matching FFmpeg CUDA/CUVID |
| --- | ---: | ---: |
| [SMM0005.rcv](https://fate-suite.ffmpeg.org/vc1/SMM0005.rcv) | 17/24 | 24/24 |
| [bloodyback.wmv](https://samples.ffmpeg.org/V-codecs/WMV9/B-frames/bloodyback.wmv) | 74/1769 | 1766/1769 |
| [guitar.wmv](https://samples.ffmpeg.org/V-codecs/WMV9/B-frames/guitar.wmv) | 163/4886 | 4886/4886 |

FFmpeg reports a demux error on SMM0005, but emits all 24 declared
pictures without `-xerror`. Zero-based frames 9, 11, 13, 15, 17, 19 and 21
differ from software, all B pictures. Both WMV files also show P-picture
differences.

The only BI pictures in `bloodyback.wmv` are display frames 1289, 1307
and 1331 (zero-based). FFprobe reports them as B. Matching the displayed
frames to packets by position and size gives headers starting with
`8f e0`, `0f e0` and `0f e0` respectively. After the two frame counter
bits, each has PTYPE `00` and BFRACTION `1111111` (index 22, BI).
These are exactly the three frames where VA and CUVID disagree.
Both EGL planes match FFmpeg software byte for byte on all three.
The cause of the CUVID discrepancy remains open.

### Main Profile conformance check

See the [FFmpeg patches and verification script](ffmpeg/vc1/README.md).

For the observed differences, the RTX 5070 VA/EGL output agrees with
[SMPTE ST 421:2013](https://pub.smpte.org/doc/st421/20131008-pub/).
An isolated FFmpeg 8.1.4 software build with the following Main Profile
rules applied matched **6,679/6,679** displayed frames in the three original
streams above. Both NV12 planes matched byte for byte, without injecting
hardware references or disabling filtering. The stock software decoder
omits these cases. This comparison is specific to the streams tested.

[Section 8.4.5.4, Figure 68](https://pub.smpte.org/doc/st421/20131008-pub/st0421-2013.pdf#page=191)
requires a Main Profile adjustment to the future P anchor's co-located
vector before buffering for B prediction. It preserves the fractional
bits. The experimental build applied the equivalent adjustment on read,
before temporal scaling in `ff_vc1_pred_b_mv`. FFmpeg's existing limits
after scaling serve a different purpose.

[Section 8.6.4.1, pp. 186–191](https://pub.smpte.org/doc/st421/20131008-pub/st0421-2013.pdf#page=206)
specifies exceptions to generic P-picture deblocking. The experiment
changed the boundary decisions in `vc1_p_h_loop_filter` and
`vc1_p_v_loop_filter`, retaining the original pixel filter.

1. An intra-coded first macroblock or intra-coded first luma block
   triggers full top and left edge filtering for blocks of single-vector
   inter macroblocks throughout the picture. Internal subblock edges
   retain their usual rules.
2. At the left edge of lower-right luma block 3, compare motion using
   blocks 2 and 3 but use coding and subblock information from **1 and 3**.
   This explains the concentration of errors at that edge. The standard
   also specifies an AC coefficient test for intra block 1 with inter block 2.
3. A coded 4×4 transform on either side selects the full edge. For the
   special edge in item 2, test blocks 1 and 3. An uncoded block in a
   macroblock signalling 4×4 transforms counts as 8×8 here.
4. Chroma boundary decisions use range-limited chroma vectors
   ([Figure 62](https://pub.smpte.org/doc/st421/20131008-pub/st0421-2013.pdf#page=182)).
   Explicitly applying this limit made no additional difference here.

With motion-vector adjustment and items 2 and 3, all of SMM0005 and
guitar matched. In bloodyback, comparing P pictures with identical
incoming references isolated exactly 119 mismatches among 846 P pictures.
These were precisely the 119 with an intra-coded first luma block.
Adding item 1 removed the remaining differences in an independent
full decode. Neither the mixed intra/inter special case in item 2 nor
the chroma limit has dedicated fixture coverage.

### Main Profile error analysis

On the RTX 5070 with R620.85.02 and FFmpeg 8.1.4, all I pictures matched.
The table counts differences over both visible NV12 planes in display order.
A level is one step in an 8-bit component. The peak is the largest absolute
component difference anywhere in that picture type.

| Stream | P peak | B peak | B pictures with peak >16 | Samples differing by >16 |
| --- | ---: | ---: | ---: | ---: |
| SMM0005 | 0 | 158 | 6 of 11 | 4,144 |
| bloodyback | 15 | 206 | 74 of 884 | 40,495 |
| guitar | 16 | 185 | 49 of 2,442 | 3,565 |

Two independent effects account for the discrepancies. The experiments
below used a separate software decoder build. Its unmodified WMV3 output
first matched the installed FFmpeg software decoder byte for byte.

**B-picture motion prediction.** In `libavcodec/vc1_pred.c`, just before
the four calls to `scale_mv` in `ff_vc1_pred_b_mv`, apply the following
Figure 68 rule to the co-located vector from the future anchor. Use the
result for both prediction directions, including predictors retained for
neighbouring macroblocks. Leave the subsequent vector limits in place.

```c
// mv is in quarter-pixel units. Use the corresponding axis for each call.
// mb is the zero-based macroblock coordinate, count is the axis length in MBs.
int integer = mv >> 2;
int limited = av_clip(integer, -8 * (mb + 1), 8 * (count - mb));
int input_to_scale_mv = 4 * limited + (mv & 3);
```

For example, on the top row a vertical vector of −47 becomes −31.
At half temporal distance with quarter-pixel precision this changes the
forward predictor from −23 to −15. The difference can propagate to
neighbouring blocks. Preserving the fractional bits matters. With this
change alone all 24 SMM0005 pictures match and the WMV peaks drop to 17.

**P-picture in-loop filtering.** Clear only LOOPFILTER in copies of the
WMV3 sequence metadata (`4e291a11` → `4e211a11` in bloodyback and
`4e391a11` → `4e311a11` in guitar). Decode the modified streams through
both VA/EGL and software. All 3,207 P pictures now match stock software.
199 and 212 B pictures respectively still differ. Applying the vector
rule above to the software decoder makes all 6,655 pictures match on
these modified streams.

A second control kept the original streams and filtering enabled. After
`ff_vc1_decode_blocks` save each software P reconstruction for comparison,
then replace its pixels with the corresponding NVDEC reconstruction before
using it as a reference. Leave the software motion vectors untouched.
Without the vector change the same counts of B pictures still differ
(199 and 212, peaks 206 and 185). With the change **every B picture
matches**. The substituted P pictures do not count as passes.

| Original stream with identical incoming references | Differing P samples before substitution | Peak | Samples differing by 1 |
| --- | ---: | ---: | ---: |
| bloodyback | 69,221 | 6 | 57,595 |
| guitar | 176,184 | 8 | 133,526 |

Every differing P sample touches a 4×4 block boundary. About 80% lie
along the lower half of the internal vertical luma edge of a 16×16
macroblock. Reusing the resulting references spreads these differences
over subsequent pictures.
The normal regression tests still use unmodified FFmpeg and exact comparisons.

### Advanced Profile limitations

A separate FFmpeg CUDA/CUVID download matched the four original streams
and 65 of 72 generated pictures. All seven BI pictures differed from
software, which reconstructed the original I image as expected. The
eleven field-bi pictures containing a BI field also differed from CUVID
while matching software and VDPAU. The direct VA path matched software
on all of those pictures too. The cause of the CUDA/CUVID difference
remains undetermined.

Fragmented slices remain unsupported. VA reports picture
post-processing but lacks a separate sequence POSTPROCFLAG. Inferring the
flag from nonzero picture post-processing is unverified for streams that
signal the flag and use a zero picture value.
