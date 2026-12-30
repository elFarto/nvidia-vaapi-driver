# Direct H.264 decode and EGL import

The former compatibility suite decoded a 640×360 progressive 8-bit 4:2:0
Constrained Baseline Annex B stream with one slice per picture, picture order
count type 2 and one short-term reference. The stream has one IDR followed by
eleven P pictures, so it displays in decode order. GStreamer parsed the SPS,
PPS and slice headers in the tester; the current VA frontend parses the VA
buffers instead. FFmpeg supplied the NV12 reference by default or VDPAU with
the old `--vdpau-reference` option. The compatibility executable has been
removed; its fixture remains in `build/tests/fixtures` for the VA checks.

```sh
meson setup --reconfigure build -Dtest_groups=regression
meson test -C build --suite regression-h264
```

`meson compile -C build vdpau-references` still generates the historical VDPAU reference
files on a system with a working VDPAU display.

## Kepler on R470

The GTX 760 (GK104, driver 470.256.02) uses the same Annex B parser and
reference tracking as newer GPUs. Its [split decoder](../src/va/nvdec/h264_mspdec.c)
submits separately to MSVLD and MSPDEC on the two [A06F channels](rm-portability.md#mpeg-2-on-kepler).
The commands follow the [GTX 760 capture](https://github.com/elFarto/nvdec-compat/issues/3#issuecomment-7704032515).
Nouveau's [bitstream](https://github.com/chaotic-cx/mesa-mirror/blob/main/src/gallium/drivers/nouveau/nouveau_vp3_video_bsp.c)
and [reconstruction](https://github.com/chaotic-cx/mesa-mirror/blob/main/src/gallium/drivers/nouveau/nouveau_vp3_video_vp.c)
layouts helped identify the fields.

* MSVLD takes the SPS and PPS fields as individual words at the address
  supplied to method `0x400`. The stream has a three-byte start code,
  the slice NAL and two padded end-of-stream markers. The single slice
  starts at offset zero. Methods `0x404` through `0x418` describe the
  intermediate parameters, ring and macroblock history.
* MSPDEC takes a 0x220-byte picture setup at method `0x710`. Its first
  0x30 bytes describe dimensions, pitches, field offsets and scratch sizes.
  The remaining bytes match the packed flags through the end of the scaling
  lists in NVIDIA's [nvdec_h264_pic_s](../open-gpu-doc/classes/video/nvdec_drv.h).
  The decoded picture buffer starts at offset 0x40 and the scaling lists
  start at 0x140.
* Two surfaces alternate between destination and short-term reference.
  The current picture and its co-located motion data use the same slot
  index. The first three addresses start at `0x72c` and the remaining
  fourteen at `0x400`. Unused entries point at the current picture.
  The verifier reads the field-separated NV12 tiles directly from system
  memory. This path skips EGL and DMA-BUF.

All 12 pictures matched the FFmpeg software and pre-generated VDPAU
references exactly. A separate FFmpeg CUDA hardware download on the
GTX 760 matched both references. An additional moving testsrc2 run used
70 frames and a fixed 35-frame GOP with the same Baseline settings.
It matched FFmpeg software across four frame number wraps and a second
IDR. These tests cover one reference and one slice per progressive I/P
picture. See the [VA-API suite](#va-api-on-gtx-760) for broader coverage.

## Pascal and Blackwell traces

The GTX 1060 (GP106, 580.196.11) and RTX 5070 (GB205, 615.78.08) VDPAU captures used the same Annex B input. All 12 pairs of setup dumps matched byte for byte. Each dump spans 768 bytes up to the slice offsets at `+0x300`. The in-tree `nvdec_h264_pic_s` occupies 764 bytes. The remaining four bytes are outside the struct. No earlier descriptor variant was needed for this fixture.

| Captured command | GP106 | GB205 |
|---|---|---|
| FIFO / decoder | C06F / C2B0 | CA6F / CFB0 |
| Application / watchdog / control | 3 / `0x0effffff` / `0x2053` | Same |
| Host acquire word order | VA high, low, value, `0x1001` | VA low, high, value, zero, `0x1000` |
| Acquire plus NVDEC picture commands | 103 words | 104 words |
| NVDEC execute / slot release / completion release | 0 / 1 / `0x101` | Same |
| Native NV12 modifier on both planes | `0x03000000004fe011` | `0x0300000000606011` |

Picture 10 crossed the pushbuffer wrap. Its two segments contained 89 and 14 words on Pascal and 80 and 24 on Blackwell. Excluding the intervening host release and joining the segments gives the same NVDEC method sequence on both GPUs for every picture. VDPAU sets the macroblock history address, control, stream, picture index, setup, slice offsets, co-located data and history. It writes all 17 luma and 17 chroma bases before execution. Each slot uses the same base for both planes. The first two slots alternate the destination and previous reference. Pascal reused the first two destination addresses for pictures 11 and 12. Blackwell used 12 distinct destinations in this run.

The former direct compatibility implementation waited for completion and finished sampling before reusing a surface. It bound only the two needed slots, requested firmware status and waited on one release per picture. The current VA backends submit asynchronously and are documented in the sections below.

## Submission and references

1. Allocate the profile’s C2B0 or CFB0 NVDEC object on the existing channel and select H.264 application 3. Allocate a mapped scratch buffer for the NVIDIA picture descriptor, slice offsets, bitstream, history, macroblock history, co-located motion data and status. [Channel setup](gpu-initialization.md) [H.264 application and methods](../open-gpu-doc/classes/video/clc9b0.h)
2. Populate `nvdec_h264_pic_s` from the active SPS, PPS and slice header. Bind the bitstream and the offset of its single Annex B slice. The CFB0 trace included 16 bytes past the slice. The direct path zero-fills this padding. The observed history sizes and watchdog value come from the trace for this geometry. [Firmware descriptor](../open-gpu-doc/classes/video/nvdec_drv.h#L873) [Implementation](../src/va/nvdec/h264_nvdec.c)
3. Alternate between two picture slots and give the current picture its own co-located index. For each P picture, install the preceding picture as a short-term frame in the DPB and retain its surface and co-located data. The luma and chroma methods take the same allocation base for each slot. The descriptor supplies the chroma offset. Wait for the NVDEC fence and check the completed macroblock count and error status before sampling.
4. Use KBL, `gob_height=0`, `output_memory_layout=0` and 640-byte pitches. Export each original VRAM allocation as a PRIME DMA-BUF and import it once into EGL as NV12 with the modifier reported for that GPU above, Y at offset zero and UV at `0x3c000`. The synchronous EGL comparison completes before a slot is reused. Decode, reference reads and EGL sampling share the two allocations. [DMA-BUF export](../src/va/drm/dmabuf.c) [EGL comparison](../tests/va_mpeg2_egl.c)

All 12 displayed frames on each GPU had zero differing RGB pixels against VDPAU, with two EGL imports per run. The NV12 files downloaded through VDPAU on both machines also matched the software reference byte for byte. This verifies the visible result through standard EGL sampling. Main and High profiles, B pictures, multiple slices and larger reference pools are outside the current implementation.

## VA-API on RTX 5070

The [VA adapter](../src/va/va/decode/h264.c) and
[application-3 backend](../src/va/nvdec/h264_nvdec.c) support 8-bit 4:2:0
Constrained Baseline, Main and High, including interlaced Main and High
streams on NVDEC GPUs. On Blackwell, the separate
[NEW_H264 application-8 backend](../src/va/nvdec/h264_new_nvdec.c) also handles
High 10 progressive 4:2:0 with P010 surfaces and High 4:2:2 progressive 4:2:2
with P208/P210 surfaces on Blackwell. MBAFF streams still use application 3. The removed compatibility
executable had a smaller single-reference implementation.

All three VA-API H.264 backends submit asynchronously. The H.264 state tail
carries DPB positions, picture-slot assignments and field-pair state until
retirement; each job owns its input mapping and pins the auxiliary allocation
holding history, macroblock history, co-located motion data and filter
scratch. Queued NVDEC or MSPDEC reconstruction jobs execute in submission
order, so no host worker is required. The RTX 5070 suite was rechecked with
asynchronous submission; the Kepler MSPDEC asynchronous path still needs a
GTX 760 rerun.

FFmpeg supplies complete escaped slice NALs, picture parameters, raster-order
scaling lists and the decoded picture buffer (DPB). The adapter normalises
each slice to a three-byte Annex B prefix followed by the NAL header and
payload, records the prefix offsets and adds 16 zero bytes after the last
slice. It uses the first slice's active reference counts for the picture
defaults. The compressed headers carry explicit overrides. The coded size
comes from the picture dimensions in macroblocks. For the 398×258 fixture,
the decoder reconstructs 400×272 and the EGL test compares the visible crop.

### Reference lifetime and temporal direct prediction

The driver handles three different indices.

* VA can reorder its 16 reference entries on every submission. The adapter
  pins the surfaces and copies the frame numbers, field order counts and
  short/long-term marking. The context checks ownership before submission.
* NVDEC has up to 17 picture bases, allowing a destination alongside 16
  references. The backend keeps the picture and co-located data indices
  equal. It finds a live slot by the surface's last successful writer
  sequence and binds the reconstruction allocation as both plane bases.
* Each reference also needs a stable position in the firmware's 16-entry
  DPB. Keep the surviving entries in place, then fill holes with newly
  referenced frames. The destination joins the DPB on its first use as a
  reference. The decoder stores indices and sequence numbers only. Surface
  pins belong to the current submission.

A CUVID trace on 620.85.02 showed holes left by retired references.
Compacting the DPB in VA order broke temporal direct B prediction on the
second displayed frame. Sorting by picture slot delayed the failure until
reference eviction. Preserving the DPB positions fixed both cases.

#### Long-term references and DPB stress

The frontend carries the long-term marking and long-term frame index from
each VA reference into the firmware DPB entry. Long-term entries use marking
2, short-term entries marking 1, and only the present field carries the
marking for an unpaired reference. The validation rejects conflicting
short- and long-term flags, long-term indices above 15, out-of-range
short-term frame numbers and duplicate reference surfaces. Application 8's
generated lists append long-term references after the short-term order,
sorted by long-term frame index; application 3 leaves list construction to
the firmware from the same DPB entries.

The checksum-pinned FATE High profile fixture `FRext/FRExt_MMCO4_Sony_B.264`
(352×288, 60 frames) covers IDR long-term marking, adaptive MMCO operations
1, 2, 3, 4 and 6, long-term frame-index reassignment and release. A generated
398×258 High stream adds 144 frames with sixteen references, B-pyramid
pictures, three slices and repeated IDR resets. Both fixtures matched FFmpeg
software byte for byte and their frame/field metadata matched in both export
modes on the RTX 5070. They also passed on the GTX 1060 and GTX 760
application-3/MSPDEC paths. Unit tests exercise a full 17-slot DPB with a
long-term entry, an evicted slot reused as the target and the freed DPB
position filled on the next reference.

### Auxiliary memory

Let W and H be the coded dimensions in macroblocks. Round byte sizes up to
256 bytes. A decoder-owned VRAM allocation contains the following regions.

| Region | Bytes |
| --- | ---: |
| History | 3 × W × 256 |
| Macroblock history | align(104 × W) |
| Co-located motion data | (num_ref_frames + 1) × align(64 × W × round_up_even(H)) |

The history calculations follow libnvcuvid 620.85.02 at 0x3aed7. Measuring
writes into a temporary diagnostic mapping on GB205 gave slot strides of
11,008 bytes at 17×10 macroblocks, 28,928 at 25×17, 61,440 at 40×23 and
522,240 at 120×68. Only the per-picture setup, status, offsets and stream
use the growable CPU mapping. Growing that mapping preserves the reference
motion data. The application-3 backend checks firmware errors and the
decoded macroblock count before reporting success.

#### Application 8 layout and High 10

The driver selects application 8 when the chosen decoder class is CFB0.
The FIFO class and architecture ID do not determine the H.264 layout.

Application 8 writes the same per-picture setup/status/input CPU mapping but
uses a different compact picture setup and a different VRAM layout. The
descriptor is 0x2e0 bytes and does not include an application-3 slice offset
table. Its [fields](../open-gpu-doc/classes/video/nvdec_drv.h) were recovered
from CUVID traces on GB205 and 620.85.02:

* `0x040..0x13f` holds 16 compact 16-byte DPB entries. `0x140`, `0x160` and
  `0x180` hold three 32-byte prediction lists. Each entry stores a DPB
  position in the low five bits, bottom-field parity in bit 5 and `0x1f` as
  the sentinel. The MVC arrays at `0x1a0` and `0x1b0` are filled with `0x1f`.
* `0x1c0` and `0x1c4` hold the timer and stream length. Format and depth bits
  are at `0x1c9`/`0x1ca`, picture and co-located slot indices at `0x1cc`,
  pitch and depth at `0x1ce`, dimensions and sample depth at `0x1d4`, syntax
  flags at `0x1de`, field and POC state at `0x1e8..0x1f3`, and the scaling
  lists at `0x200..0x2df`. VA raster-order 4×4 and 8×8 scaling lists copy
  directly into that range. For High 10, the descriptor stores
  `pic_init_qp_minus26 - 6 * (bit_depth - 8)`, matching FFmpeg's CUVID path.
* Frame pictures use frame-number order in list 0 and picture-order-count
  order in lists 1 and 2. When lists 1 and 2 are identical, their first two
  entries are swapped. Field pictures interleave top and bottom variants,
  starting with the current field, and set the parity bit. A reference that
  exists only as one field emits only that field. The `is_field` bit retained
  in a DPB entry describes a complementary pair or unpaired field.

The channel uses a `0x300`-byte pushbuffer slot and 64-bit, non-incrementing
address packets (`opcode 3`, count 2, low address word and a zero high word)
for address methods; scalar methods remain increment count 1. The command
sequence sets application 8, control `0x52053`, setup, input, all 17 luma and
chroma bases, co-located data, status, picture index, scaling list, filter
buffer, intra-top buffer, unnamed method `0x4dc`, then execute. Application 8
does not send the separate slice-offset, history or macroblock-history
methods. The compact setup zeroes status and the backend checks only firmware
`error_status`, `mbs_in_error` and `slice_header_error_code`; application 8
leaves `mbs_correctly_decoded` at zero even in CUVID traces.

Application 8's co-located buffer starts at the aux base, without the
history and macroblock-history prefix used by application 3. Measuring GPU
writes through a temporary coherent mapping on GB205 gave these per-slot
strides, where `pitch16` is the descriptor's luma pitch in 16-pixel units:

| Picture type | Slot stride |
| --- | ---: |
| `frame_mbs_only_flag` set | `32 × align8(pitch16) × round_up_even(H)` |
| `frame_mbs_only_flag` clear | `128 × round_up_even(W) × round_up_even(H)` |

The frame-only measurements were 30,720 bytes at 40×23/pitch16 40, 18,432
at 25×17/pitch16 28, 12,288 at 20×15/pitch16 20, and 261,120 at
120×68/pitch16 120. PAFF measurements were 176,640 bytes at 45×30 and 50,688
at 22×18. 8-bit and 10-bit streams use the same stride for the same geometry.
The colocated allocation holds `(num_ref_frames + 1)` slots; scratch begins at
the next 64 KiB boundary. Filter scratch is at offset zero, intra-top at
`W × 256 + 0x100`, and method `0x4dc` at intra-top plus
`align256(64 × W)`. The scratch span is
`align64K(max(0x10000, 2 × scratch_extra))`. Reusing the application-3
workspace size overlapped the third colocated slot and produced
`error_status=13` on later PAFF pictures.

High 10 requires a decoder class with 10-bit H.264 support and a backend
that can output P010. On Blackwell the
same backend also handles progressive High 4:2:2 with 8-bit P208/NV16 and
10-bit P210 surfaces; `VAProfileH264High422` is advertised when the chroma
capability and both surface formats exist. The adapter accepts 1 or 2 in
`bit_depth_minus8`, and rejects other depths, unsupported chroma and High 10
or High 4:2:2 field/MBAFF syntax. P208/P210 likewise use the native
block-linear export path; linear 4:2:2 conversion is not implemented.

The High 4:2:2 setup follows the CUVID 620.85.02 trace: the low format byte at
`0x1ce` uses a depth code one higher than 4:2:0 (`0x0c` for 8-bit and `0x24`
for 10-bit), and `0x1db` stores `chroma_format_idc << 60` (`0x10` for 4:2:0,
`0x20` for 4:2:2). The syntax word at `0x1de` stores `pic_init_qp_minus26`
without the High 10 `6 * (bit_depth - 8)` subtraction for 4:2:2. The compact
setup is currently used with two-GOB blocks; taller client or imported
presentation layouts use the copy path until its GOB-height field is
established. The 4:2:2
chroma plane retains the full coded height. The display script skips its High 10 and High 4:2:2 fixtures when `vainfo`
does not report `VAProfileH264High10` or `VAProfileH264High422`; set
`NV_TEST_HIGH_DEPTH=1` or `NV_TEST_HIGH_422=1` to force them. FFmpeg 8.1 does
not expose VA-API for H.264 4:2:2, so the High 4:2:2 fixtures use the direct
VA-API client in `tests/va_h264_422_egl.c`.

#### 8K H.264 on CFB0

CFB0 advertises up to 8192 pixels on each axis and 262,144 macroblocks.
On the RTX 5070 with driver 620.85.02, native EGL import matched both visible
planes against FFmpeg software decode for every displayed frame, including
delayed pictures. The following checks are opt-in because the raw reference
files can each take hundreds of megabytes.

```sh
NV_TEST_H264_8K=1 meson test -C build --suite regression-h264
```

| Coded size | Profile | Output | Slices per picture | Frames |
|---|---|---|---:|---:|
| 7680×4320 | High | NV12 | 4 | 6 |
| 7680×4320 | High 10 | P010 | 4 | 6 |
| 7680×4320 | High 4:2:2, 8-bit | P208/NV16 | 1 | 4 |
| 7680×4320 | High 4:2:2, 10-bit | P210 | 1 | 4 |
| 8192×8192 | High | NV12 | 1 | 3 |

The four-slice fixture starts slices at macroblocks 0, 32640, 64800
and 97440. The last address becomes 31904 in libva's 16-bit
`first_mb_in_slice`, which previously triggered the out-of-order check.
For pictures with more than 65536 addressable macroblocks, the frontend
reads the first unsigned Exp-Golomb value from each slice NAL. It checks
the low 16 bits against VA, then checks the full address against picture
bounds and the previous slice. Field and MBAFF pictures use half the
frame's address count. These hardware checks cover progressive pictures.

#### High-depth profile boundaries

Profile selection filters each profile's RT formats by both the GPU surface
formats and the codec's reported maximum bit depth. High 10 is advertised
only when 10-bit 4:2:0 and P010 exist; High 4:2:2 can be advertised for an
8-bit 4:2:2 surface or for 10-bit P210 when the maximum depth allows it, and
`VAConfigAttribRTFormat` lists only the formats that survive both filters.
At context decode time the H.264 adapter requires the stream's chroma and bit
depth to match a format selected for that config, as well as the target
surface format and configured maximum depth. A High 10 config rejects 8-bit
or 4:2:2 streams, a High 4:2:2 config rejects 4:2:0, and a config restricted
to `VA_RT_FORMAT_YUV422` rejects 10-bit 4:2:2. Unit tests in `va_profiles`
and `va_h264` cover these depth, chroma and surface-format boundaries.

### FFmpeg 8.1.4 High 4:2:2 playback

On RTX 5070 / 620.85.02, FFmpeg's `h264_slice.c` offers software pixel
formats for 8/10-bit 4:2:2 without offering VA-API. The VA profile map also
lacks High 4:2:2. With the original playback command, GDB showed the 8-bit
software frame entering `hwmap` as yuv422p, followed by a fault in
`av_frame_replace` from `hwmap_filter_frame`. The playback runner requires
`format=vaapi` before `hwmap` so software fallback fails filter negotiation
before reaching this path.

An [experimental FFmpeg 8.1.4 build](ffmpeg/README.md#va-api-playback) added the VA candidate, profile and
[semiplanar format mappings](hevc-nvdec.md#ffmpeg-814-surface-negotiation).
The 8-bit inputs passed. The 10-bit input submitted four pictures but failed
at surface sync. FFmpeg's PPS parser adds `6 * (bit_depth_luma - 8)` to
`init_qp`. For this stream, `pic_init_qp_minus26` in the bitstream was
−3 and FFmpeg passed +9. Subtracting the offset in the experimental VA
adapter for 4:2:2 restored the syntax value used by the direct client.
All 128 frames across the three clips then matched software through EGL
with the VA driver unchanged. The experiment left the existing High 10
4:2:0 convention alone.

### Display verification

Run after generating the test samples. FFmpeg needs the native
`h264` decoder with VA-API support, libx264 and DRM PRIME. Check with
`ffmpeg -h decoder=h264` before running the suite. The Fedora 45
`ffmpeg-free` build on the test machine listed only `libopenh264` for
H.264 decoding. The script downloads checksum-pinned
[FFmpeg conformance streams](https://fate-suite.ffmpeg.org/h264-conformance/)
and [twofields_packet.mp4](https://fate-suite.ffmpeg.org/h264/twofields_packet.mp4)
on first use. The cache defaults to `build/h264-samples` and can be overridden
with `VA_SAMPLE_CACHE` pointing to the parent of `h264-samples`. Install matching libavutil headers or set
`FFMPEG_INCLUDE` to enable the frame and field metadata comparison.

```sh
meson test -C build --suite regression-h264
NVD_SPLIT_PLANES=1 meson test -C build --suite regression-h264
```

On RTX 5070 with 620.85.02, all 1,259 displayed frames passed through EGL in
each export mode: 1,179 NV12 frames and 80 P010 High 10 frames, each matching
FFmpeg software byte for byte. EGL sampled the original reconstruction
surfaces with modifier `0x0300000000606011`. Only the test probe reads pixels
back. The generated Main, High, High 10, temporal, wrap and scaling clips are
temporary.

| Profile | Visible size | Frames | Coverage |
| --- | --- | ---: | --- |
| Constrained Baseline | 640×360 | 12 | Compatibility Annex B I/P fixture |
| Main | 640×360 | 48 | CABAC, I/P/B, four slices, second IDR |
| High | 640×360 | 48 | Four slices and 8×8 transform mode |
| High | 398×258 | 96 | 16 references, temporal direct prediction and eviction |
| High (FATE MMCO4) | 352×288 | 60 | IDR long-term marking, adaptive MMCO 1/2/3/4/6 and index reuse |
| High (generated DPB stress) | 398×258 | 144 | 16 references, B-pyramid, IDR resets and three slices |
| Constrained Baseline | 284×160 | 40 | CAVLC, POC type 2 and frame number wrap |
| High | 1920×1080 | 16 | Explicit scaling matrices and cropped output |
| High 10 | 640×360 | 48 | Four slices, B pictures, P010 and application 8 |
| High 10 | 398×258 | 32 | 8 references, temporal direct, scaling matrices and cropped P010 |
| High 4:2:2 | 640×360 | 4 | Progressive I/P, direct VA-API client, P208/NV16 8-bit and P210 10-bit |

### PAFF and MBAFF

On GB205, `rmtrace-cuvid.so` with FFmpeg's `h264_cuvid -deint weave`
captured two paths. CUVID used application 8 (NEW_H264) for the Sharp
PAFF streams and application 3 (H264) for the Motorola MBAFF clips.
See the [class header](../open-gpu-doc/classes/video/clc9b0.h).
The Blackwell backend follows that split: it opens application 8 for
8-bit progressive, High 10 and PAFF pictures, and opens application 3 when
the SPS enables MBAFF. The old direct backend remains available for GPUs
without application 8 and for MBAFF on Blackwell. No additional presentation
surface or conversion was needed.

* **Picture-adaptive frame/field coding (PAFF).** Each Sharp PAFF clip
  produced seven frame and sixteen field submissions for fifteen displayed
  frames. Set the full frame height in the descriptor for both submissions.
  NVDEC reported 675 macroblocks per field and 1,350 per frame at 720×480.
  Pair fields by target, frame number and opposite parity. The submit path
  verifies the previous writer and retains the reconstruction allocation.
  Both fields share the same picture and motion slot.
* **First-field prediction.** On the second submission FFmpeg can list
  the target itself as a reference. Use the already pinned target for
  that DPB entry. The CUVID trace marked just the available field,
  repeated its POC in both entries and set `is_field`. Preserve this
  last bit on subsequent references even when VA describes a complete
  pair without parity flags. Non-reference field pairs also reuse their
  slot, without adding a reference.
* **Macroblock-adaptive frame/field coding (MBAFF).** Submit one frame
  with `MbaffFrameFlag` set when the SPS enables adaptive coding and
  `field_pic_flag` is zero. NVDEC parses the macroblock-pair decisions
  and reports the full macroblock count. The generated testsrc2 clips
  weave adjacent 50 Hz samples. x264 reported field-coded inter macroblocks
  for both top-first and bottom-first encodes.

The [regression suite](../tests/check-va-h264.sh) compared another 715
displayed NV12 frames in each export mode. Each row passed through EGL
on the RTX 5070 with the same modifier as progressive decoding.

| Fixture | Visible size | Submissions | Displayed frames |
| --- | --- | ---: | ---: |
| Sharp MP PAFF 1r2 and 2, mixed frame/field, POC type 1 | 720×480 | 46 | 30 |
| Sharp MP Field 1–3 | 720×480 | 90 | 45 |
| Aurora two-slice field pictures | 352×288 | 100 | 50 |
| Two fields per MP4 packet | 1920×1080 | 294 | 147 |
| Bottom-first Sharp PAFF 1r2 and 2, mixed frame/field | 720×480 | 46 | 30 |
| Bottom-first Aurora, two slices per field | 352×288 | 100 | 50 |
| Bottom-first variant of twofields_packet, Annex B | 1920×1080 | 294 | 147 |
| Four Motorola MBAFF streams including CABAC and CAVLC | 720×480 | 120 | 120 |
| Generated top-first and bottom-first MBAFF, three slices | 640×360 | 96 | 96 |

The [cadence probe](../tests/va_cadence.c) checked FFmpeg's frame
classification and field order after DRM PRIME mapping against the
software path. The exported NV12 contains both fields in alternating
lines. Deinterlacing remains a downstream playback decision.

#### Bottom-first PAFF

The [fixture generator](../tests/gen-h264-bff.py) creates temporary Annex B
variants of four checksum-pinned streams. It removes the original timing
SEI and inverts `bottom_field_flag` in every field slice, including both
slices of each Aurora field. The POC type 0 clips keep the earlier POC on
the first coded field. For the Sharp POC type 1 clips the generator also
changes `offset_for_top_to_bottom_field` from +1 to −1 in the SPS.
Frame-coded slices keep their original payloads.

FFmpeg `trace_headers` confirmed 213 bottom-then-top pairs and 14 frame
pictures. With the cadence probe enabled, the test requires 50 and 147
consecutive `BT` pairs for Aurora and the 1080i clip respectively. Each
Sharp clip must alternate `BT` and `P`, starting and ending with `BT`.
The test checks this pattern against FFmpeg software decode, then compares
the VA output with that reference in display order. All 227 frames passed
both the metadata check and native EGL sampling in each export mode.

High 10 progressive 4:2:0 with P010 is verified through application 8.
Progressive High 4:2:2 8-bit (P208/NV16) and 10-bit (P210) were verified on
RTX 5070 / 620.85.02 with a direct VA-API I/P fixture and EGL sampling of
separate exported planes (4 frames each, exact match to FFmpeg software output).
High 10 or High 4:2:2 interlaced/MBAFF streams, High 4:4:4, fragmented slices,
slice groups, FMO, ASO, data partitioning and SI/SP are unsupported and
rejected. Linear P010/P208/P210 conversion remains outside this implementation.

#### Unsupported syntax rejection

The H.264 adapter rejects unsupported tools before submission with
`VA_STATUS_ERROR_UNIMPLEMENTED`: monochrome and 4:4:4 chroma, separate colour
plane coding, bit depths other than 8 or 10, mismatched luma/chroma depth,
slice groups/FMO, redundant picture counts, SI/SP slices, fragmented slice
buffers, data-partition NAL units and arbitrary/non-raster slice order.
High 10 or High 4:2:2 field/MBAFF syntax is rejected the same way. Structural
errors such as an odd interlaced macroblock height, inconsistent
frame/field flags, a current picture ID that does not match the target,
out-of-range or duplicate references, out-of-range macroblock addresses,
duplicate slice starts, NAL reference mismatches and malformed NAL headers
return `VA_STATUS_ERROR_INVALID_PARAMETER` or `VA_STATUS_ERROR_INVALID_SURFACE`.
Unit tests in `tests/va_h264.c` assert each rejection path.

## VA-API on GTX 1060

The three-GPU test machine ran NVIDIA 470.256.02 and FFmpeg 8.1.4.
`NVD_GPU=0` selected the GTX 1060 (GP106) for decoding throughout.
The DRM render node selected the presentation device and EGL renderer.
Check the NVIDIA minor numbers and DRM nodes before reusing these commands.

```sh
meson configure build -Dtest_routes=0@129,0@128+linear,0@130+linear
meson test -C build --suite regression-h264
NVD_SPLIT_PLANES=1 meson test -C build regression-h264-0@129
```

The 1060 sampled the original tiled NV12 reconstruction. For another
NVIDIA display the C1B5 copy engine writes block-linear system memory while
reference pictures stay in VRAM; for Intel the output is linear. The
GTX 1060 cross-NVIDIA row above records the earlier linear presentation run;
the pair now uses the shared block-linear modifier. `NV_TEST_LINEAR=1`
tells the EGL probe to require modifier zero for the Intel route.
The driver chooses the presentation layout from the DRM device.

All generated, FATE and direct-API fixtures matched FFmpeg software
decoding byte for byte in display order on each renderer. The cadence
probe also matched the frame/field flags for every output, including both
field orders. The new MMCO4 and DPB stress streams add 204 progressive
frames, bringing the NV12 total to 1,179.

| EGL renderer | NV12 modifier | Progressive | PAFF and field streams | MBAFF |
| --- | --- | ---: | ---: | ---: |
| GTX 1060, single DMA-BUF | `0x03000000004fe011` | 464/464 | 499/499 | 216/216 |
| GTX 1060, split planes | `0x03000000004fe011` | 464/464 | 499/499 | 216/216 |
| Intel HD Graphics 4600 | Linear | 464/464 | 499/499 | 216/216 |
| GTX 760 | `0x03000000004fe011` | 464/464 | 499/499 | 216/216 |

## VA-API on GTX 760

The [MSPDEC backend](../src/va/nvdec/h264_mspdec.c) uses the same VA
adapter and [reference tracking](../src/va/nvdec/h264.c) as NVDEC.
MSVLD parses the Annex B slices. MSPDEC reconstructs into private,
field-separated VRAM. [MSPPP](msppp.md) weaves the fields into the native
block-linear NV12 DMA-BUF on the same GPU, or linear NV12 for other
renderers. References retain their original reconstruction and co-located
motion data. Only the verification probe reads back the exported pixels.

The four-slice Main fixture exposed a problem hidden by the single-slice
compatibility test. R470 CUVID writes `0x800` to MSVLD method `0x408`
for four slices. At `0x1fdf0` in libnvcuvid 470.256.02 it shifts the
slice count left by nine. The intermediate buffer needs 512 bytes per
slice, and the method takes its size in bytes. The former compatibility
allocation of `0x20000` divided by 256 happened to give the correct value
for one slice only. Both paths now use the [same definition](../src/common/msvld_h264.h).
The MSVLD slice table starts 128 bytes after the stream parameters.
The compressed stream ends with two padded end-of-stream NALs.

For a coded width of W macroblocks and a macroblock height rounded up
to an even number H, R470 at `0x1db50` sizes the ring as
`align256(948 * W * H + 0x21800)`. The motion stride is
`align256(64 * W * H)` bytes per slot. MSPDEC takes both sizes in
256-byte units. The 17 addresses at `0x72c…0x734` and `0x400…0x434`
follow the picture slot indices. Each complementary field pair uses
one slot. Method `0x438` carries the slice count.

On the same machine as the [GTX 1060 tests](#va-api-on-gtx-1060),
`NVD_GPU=1` selects the GTX 760. FFmpeg 8.1.4 and NVIDIA 470.256.02
matched every visible NV12 byte and frame/field flag against software
decoding in display order across all fixtures per renderer.

| EGL renderer | Presentation storage | Progressive | PAFF and field streams | MBAFF |
| --- | --- | ---: | ---: | ---: |
| GTX 760 | Local VRAM, modifier `0x03000000004fe011` | 464/464 | 499/499 | 216/216 |
| Intel HD Graphics 4600 | Linear shared system memory | 464/464 | 499/499 | 216/216 |
| GTX 1060 | Linear RM system memory in the earlier run; now block-linear RM system memory | 464/464 | 499/499 | 216/216 |

With matching libavutil headers available, run the same-GPU GTX 760 check,
the cross-NVIDIA block-linear check and the cross-Intel linear check as
follows:

```sh
meson configure build -Dtest_routes=1@130+linear,1@129+linear,1@128+linear
meson test -C build --suite regression-h264
```
