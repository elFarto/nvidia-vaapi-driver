# MPEG-2 through NVIDIA RM and NVDEC

A frame is dispatched by writing NVDEC methods into a GPU-visible pushbuffer, publishing a GPFIFO entry, updating USERD, and ringing the channel doorbell on channels that require it. The frame launch is NVDEC method `0x300` (`EXECUTE`). RM ioctls establish the channel and mappings that carry those writes.

The sequence below was captured on an RTX 5070 with NVIDIA driver 615.78.08. The standalone decoder uses the NVIDIA kernel driver for decoding and CPU readback for NV12. It was verified with the display environment and `LD_PRELOAD` unset.

The former compatibility decoder sampled native VRAM DMA-BUFs with EGL. On GTX 1060 with 580.196.11, publishing GPPut sufficed. See the [channel comparison](rm-portability.md#what-the-decoder-actually-varies) for the USERD and initialization differences. Both GPUs used the same serial picture packet. The current VA backends are [mpeg2_nvdec.c](../src/va/nvdec/mpeg2_nvdec.c) and [mpeg2_mspdec.c](../src/va/nvdec/mpeg2_mspdec.c).

## Implement the decoder

Start with the [RM ioctl reference](rm-kernel-api.md) and the [GPU initialization sequence](gpu-initialization.md). That sequence creates the device and subdevice, virtual memory objects, USERMODE doorbell mapping, error notifier, pushbuffer and GPFIFO ring, USERD, channel-child NVDEC object and fence page. The decoder below adds system-memory picture inputs and three reconstructed surfaces.

### Channel commands before the first picture

Use an incrementing packet header `0x20000000 | (count << 16) | (subchannel << 13) | (method_byte_offset >> 2)`, followed by `count` little-endian dwords. NVDEC uses subchannel 2. The class allocated in RM is CFB0. This implementation uses C9B0 method offsets where verified against the CFB0 command stream. [Host methods and GPFIFO entry fields](../open-gpu-kernel-modules/src/common/sdk/nvidia/inc/class/clca6f.h) · [NVDEC methods](../open-gpu-doc/classes/video/clc9b0.h)

| Command | Arguments | Purpose |
| --- | --- | --- |
| Host `SEM_ADDR_LO` through `SEM_EXECUTE` on subchannel 0 | Fence VA low/high, tag low/high, release operation `1` | Optional diagnostic. Wait for the tag to confirm host submission before involving NVDEC. |
| `SET_OBJECT` (`0x000`) | `classEngineID` returned by the channel control | Select the video object on subchannel 2. |
| NVDEC `SEMAPHORE_A/B/C`, then `SEMAPHORE_D` | A different fence VA high/low, tag, release operation `1` | Optional diagnostic after `SET_OBJECT`. Wait for the tag to confirm that the NVDEC object processes methods. |
| `SET_APPLICATION_ID` (`0x200`) | `NVC9B0_SET_APPLICATION_ID_ID_MPEG12` (`1`) | Select the MPEG-1/2 firmware application. |
| `SET_WATCHDOG_TIMER` (`0x204`) | `0x0fffffff` | Program the captured watchdog value. Its time unit and minimum usable setting are unconfirmed here. |

### Allocate and map the picture buffers

Allocate noncontiguous cached `NV01_MEMORY_SYSTEM` under the device for the picture setup (`0x4400` bytes) and slice stream (`0x100000` bytes). CPU-map both for writes. DMA-map them into the class `0x0070` object with device ownership and `NVOS46_FLAGS` for 4 KiB pages and deferred TLB invalidation. Enable cache snooping for the stream map. Place the picture descriptor at offset zero and the slice table at `0x200` in the setup allocation.

For direct display, allocate three device-child `NV01_MEMORY_LOCAL_USER` surfaces with `NV_MEMORY_ALLOCATION_PARAMS`. Set `owner` to the client, `type=NVOS32_TYPE_IMAGE`, and `flags=PERSISTENT_VIDMEM | MAP_NOT_REQUIRED | IGNORE_BANK_PLACEMENT` from `NVOS32_ALLOC_FLAGS_*`. Encode contiguous, big-page and block-linear attributes with the `NVOS32_ATTR` fields. Allocate `0x60000` bytes per surface. DMA-map the full size through class `0x0070`, with device ownership, 4 KiB page size and deferred TLB invalidation. These surfaces provide both output and reference storage. The diagnostic file dump used a CPU-mappable local-user variant described in the historical prototype (not tracked in this tree).

After the deferred maps and before the first GPU access to them, send device control `NV0080_CTRL_CMD_DMA_INVALIDATE_TLB` (`0x0080180c`) with `NV0080_CTRL_DMA_INVALIDATE_TLB_PARAMS.hVASpace=0` and `ALL=TRUE` (dwords `0, 1`). The omitted invalidation produced a PTE read fault at the picture descriptor VA in an earlier replay. [Memory and mapping parameters](../open-gpu-kernel-modules/src/common/sdk/nvidia/inc/nvos.h) · [Device DMA controls](../open-gpu-kernel-modules/src/common/sdk/nvidia/inc/ctrl/ctrl0080/ctrl0080dma.h)

### Assemble one picture

1. Demux video PES from 188-byte TS packets and parse the MPEG-2 elementary stream in coded order. Keep sequence dimensions, chroma and quantization state across pictures. Start with the defaults in the parser and load transmitted matrices into raster order using the MPEG-2 zigzag. Use the picture start code for coding type and extension 8 for the four `f_code` values, intra DC precision, frame structure, top-field-first, frame prediction/DCT, concealment vectors, quantizer scale, intra VLC and alternate scan. The validated path is progressive 640×360 4:2:0 with I/P/B frame pictures. [Transport and picture parser](../tests/mpeg2_ts.c)
2. Populate a zeroed `nvdec_mpeg2_pic_s` from those fields. Use `sizeof=0x158`, macroblock dimensions 40×23 and the progressive surface fields in the [surface table](#directly-share-the-mpeg-2-decode-and-reference-surface). For the complete offset tuple, set the luma top/bottom/frame offsets to `{0,0x1e0,0}` and chroma top/bottom/frame to `{0x3c0,0x4b0,0x3c0}`, in units of 256 bytes. [Firmware descriptor definition](../open-gpu-doc/classes/video/nvdec_drv.h)
3. Copy the picture's slices with their start codes to the stream allocation. Write one 32-bit byte offset per slice and a final offset equal to the length before the suffix. Append the 16-byte suffix `00 00 01 b7 00 00 00 00 00 00 01 b7 00 00 00 00` to the stream, set `stream_len` to the resulting length and set `slice_count` to the number of slices. Bounds-check both input allocations, including the sentinel and suffix.

### Submit and complete one picture

Use slot 0 for the destination. For I-pictures pass the destination in both unused reference slots. For P-pictures pass the latest I/P anchor in both. For B-pictures pass the older anchor in slot 1 and the newer anchor in slot 2. Within each slot the luma and chroma methods both receive the same surface base. The descriptor selects the plane offsets. Keep all buffer VAs valid through completion and retain reference surfaces through their last use.

The table records the Blackwell VDPAU sequence. `index` starts at 1 and increments for every coded picture. `slot` and `done` are 16-byte-aligned locations in the fence page at `+0x20` and `+0x40`. Initialize both to zero.

| Commands | Arguments and reason |
| --- | --- |
| Host `SEM_ADDR_LO` through `SEM_EXECUTE`, subchannel 4 | Slot byte VA low/high, payload `index-1` low and zero high, then `0x1000`. 32-bit acquire with switch-TSG enabled, as named in the C46F header. Gate input-slot reuse on the previous release. |
| `SET_CONTROL_PARAMS` | `0x20d1`, composed of MPEG-2, GPU timer enabled, error concealment enabled, error-frame index 1 and macroblock timer enabled. The capture establishes these values. |
| `SET_IN_BUF_BASE_OFFSET`, `SET_DRV_PIC_SETUP_OFFSET`, `SET_SLICE_OFFSETS_BUF_OFFSET` | Stream, descriptor and slice table GPU VAs, each shifted right by 8. These tell firmware where to read the picture inputs. |
| `SET_PICTURE_LUMA_OFFSETn` and `SET_PICTURE_CHROMA_OFFSETn`, for `n=0,1,2` | Destination, forward and backward base VAs, shifted right by 8. Require 256-byte alignment on all shifted addresses. |
| `SET_PICTURE_INDEX`, then `EXECUTE` | `index`, then zero (`NOTIFY_DISABLE`). Launch the picture. |
| `SEMAPHORE_A/B/C`, then `SEMAPHORE_D` | Slot **byte** VA high/low, `index`, then `1` (release, four-word structure). Publish the new slot value. |
| `SEMAPHORE_A/B/C`, then `SEMAPHORE_D` | Done **byte** VA high/low, `index`, then `0x101` (release with awaken enabled). Signal the completion point the CPU polls. |

The former serial compatibility suite omitted the host acquire and slot release. After `EXECUTE`, its channel helper appended just the done release with payload `1` in `SEMAPHORE_D` and waited for `index` before reusing the input. That kept one picture in flight and used the same packet on C06F and CA6F. Keep separate slot synchronization if several pictures can be outstanding; the current VA path submits asynchronously.

To publish a command segment, write the words into the command slot for the current PUT index. Write its GPFIFO entry as two dwords. The first is the low command VA with bits 1:0 clear. The second is `((va >> 32) & 0xff) | (word_count << 10)`. The command address here is a byte VA with a 40-bit field. Keep one entry free and wait for GET before overwriting unread entries. Advance PUT modulo 64. Use a store fence before writing `Nvca6fControl.GPPut` at USERD `+0x8c` and another before writing the work-submit token to USERMODE `+0x90`. On the tested x86-64 path the barrier is `sfence`. GPU GET is at USERD `+0x88`. [Blackwell host definitions](../open-gpu-kernel-modules/src/common/sdk/nvidia/inc/class/clca6f.h) · [C46F acquire flag](../open-gpu-doc/classes/host/clc46f.h)

Poll the low dword of the done semaphore for `index` with a finite timeout. On timeout, retain the buffers and inspect the error notifier, GPU fault log and GET/PUT. The semaphore establishes ordering. The tested packet does not set an NVDEC status buffer, so verify correctness against decoded pixels. For display order, output the preceding anchor when a new I/P anchor completes and then rotate the anchors. Output B-pictures as they complete. Flush the final pending anchor at end of stream. Wait for display sampling to finish before using a displayed surface as a new destination.

## Decode the sample and verify every frame

From the repository root, with NVIDIA's `open-gpu-doc` checkout alongside the sources:

```sh
# Recreate the bundled transport stream from the original video when needed.
ffmpeg -nostdin -i samples/smptebars_mpeg2.mp4 -map 0:v:0 -c:v copy \
    -f mpegts samples/smptebars_mpeg2.ts

# Build the historical standalone probe separately; its source is not tracked in this tree.
mkdir -p build
cc -std=gnu11 -O2 -Iopen-gpu-doc \
    -Iopen-gpu-kernel-modules/src/common/sdk/nvidia/inc \
    -Iopen-gpu-kernel-modules/kernel-open/common/inc \
    nvdec_stagea.c tests/mpeg2_ts.c -o build/nvdec_stagea
env -u DISPLAY -u WAYLAND_DISPLAY -u LD_PRELOAD \
    ./build/nvdec_stagea --mpeg2 direct.nv12

# Generate the independent reference on the NVIDIA host with a working X display.
ffmpeg -nostdin -hwaccel vdpau -hwaccel_output_format vdpau \
    -i samples/smptebars_mpeg2.ts -map 0:v:0 -an \
    -vf hwdownload,format=nv12 -fps_mode passthrough -f rawvideo reference.nv12
cmp direct.nv12 reference.nv12
sha256sum direct.nv12 reference.nv12
```

Both outputs contained **300 display-order frames**, each **345,600 bytes**, for a total of **103,680,000 bytes**. The byte-for-byte comparison passed. Both files had SHA-256 `e6823cae896d650e726c61e94bbbbd251ad491f4e1161f4303e6d65761ebb92d`. The first frame still has MD5 `71390f2ab834133097d711953e66f54f`.

The bundled sample contains 25 I-pictures and 275 P-pictures. To exercise output reordering, generate a separate stream with B-pictures and use `--input` to override the bundled file:

```sh
ffmpeg -nostdin -i samples/smptebars_mpeg2.ts -map 0:v:0 -an \
    -c:v mpeg2video -bf 2 -g 12 -frames:v 36 -f mpegts bframes.ts
./build/nvdec_stagea --input bframes.ts --mpeg2 bframes-direct.nv12
```

The same VDPAU capture and `cmp` procedure passed for all 36 frames of that stream, including 23 B-pictures.

## Progressive VA coding tools

Run `meson test -C build/backend regression-mpeg2-tools` with
a working NVIDIA VDPAU display. Use `NVD_GPU` to select the decoder and
adjust the render node for the target GPU. The script generates fresh
streams and VDPAU references, then compares the exported Y and UV planes
through EGL in display order, including the final delayed pictures.

[The generator](../samples/va/mpeg2.py) produces nine 640×360 progressive
Main Profile I/P/B streams of 12 frames each. The Meson `playback-samples`
target also publishes them as `mpeg2-va-*.m2v` for FFmpeg and GStreamer.

| Stream | Syntax exercised |
|---|---|
| `intra-matrix`, `inter-matrix` | Separate sequence header tests with asymmetric intra and non-intra tables |
| `matrix-update` | A quant matrix extension replaces both tables on the fifth picture in decode order (P). Later pictures inherit the update |
| `alternate-scan` | Alternate scan with progressive frame prediction |
| `intra-vlc`, `nonlinear` | Alternate intra VLC table and nonlinear quantiser scale in isolation |
| `dc9`, `dc10` | 9- and 10-bit intra DC precision in 8-bit video |
| `combined` | Both custom tables, alternate scan, intra VLC, nonlinear scale and 10-bit DC precision |

FFmpeg's `-alternate_scan` also selected interlaced syntax. The generator
instead changes the scan flag in each progressive picture coding extension.
This changes the reconstructed pixels, so VDPAU decodes the modified
stream for comparison. FFmpeg `trace_headers` confirmed the picture flags
and matrix loads. The two hosts produced byte-identical streams with
FFmpeg 8.1.4 and 9.0.3.

All 108 frames per GPU matched VDPAU exactly on the RTX 5070 (620.85.02),
GTX 1060 and GTX 760 (both 470.256.02), each using its own NVIDIA display
and native tiled export. These comparisons cover the VA frontend and
both hardware backends. VDPAU uses the same underlying hardware, so
this does not establish independent decoder conformance.

## Interlaced VA frame pictures

The [VA frontend](../src/va/va/decode/mpeg2.c) accepts both progressive
and interlaced frame pictures (`picture_structure = 3`). Both fields
arrive in one submission. NVDEC and MSPDEC already receive the picture
structure, field order and frame prediction/DCT flag.

The same `tests/check-va-mpeg2-tools.sh` run includes four interlaced
640×360 clips. FFmpeg's `tinterlace` combines successive 60 Hz source
frames into 30 frame pictures per second. Each pair of recipes covers
top-field-first and bottom-field-first output.

- `ildct-tff` and `ildct-bff` enable interlaced DCT with normal scan.
- `ilme-tff` and `ilme-bff` additionally enable interlaced motion
  estimation and alternate scan.

Header traces showed one I, four P and seven B pictures per clip with
`progressive_frame = 0` and `frame_pred_frame_dct = 0`. The encoder
options allow field prediction but do not prove any specific macroblock
mode such as dual-prime.

The RTX 5070 (620.85.02), GTX 1060 and GTX 760 (470.256.02) each
matched VDPAU for all 48 interlaced frames through native NV12 EGL.
The cadence probe also verified field order after DRM PRIME export on
all three GPUs. Install matching libavutil headers or set `FFMPEG_INCLUDE`
to enable this check. All four clips passed both FFmpeg and GStreamer
playback on the RTX 5070. The test TS reader in [tests/mpeg2_ts.c](../tests/mpeg2_ts.c) still requires
progressive pictures.

## Separate VA field pictures

For picture structures 1 and 2 the client submits two pictures to the same
full-frame surface. `is_first_field` determines submission order. The
frontend tracks the first field's parity and coding type. The shared
submission and planning code checks the target, dimensions, writer and
sequence and preserves the first field's reconstruction. The second
picture must have opposite parity. I/I, I/P, P/P and B/B are supported.
The P picture of an I/P pair predicts from the first field in the target,
so it needs no external forward reference.

Both hardware paths set the second-field flag and round each field up
to whole macroblock rows. A 360-line frame needs 12 rows per field.
On GK104, reused MSVLD/MSPDEC communication data caused stale fields
starting in the second group of pictures. Clearing that area on each
MPEG-2 submission fixed the mismatch. Clearing only the intermediate
parameters, bucket or temporary storage did not.

The `field-ii` and `field-ip` fixtures each cover both field orders.
The generator reuses half-height intra slices and writes field headers
and zero-motion predicted slices. Each closed group starts with I/I or
I/P, then P/P and B/B in decode order. Predicted rows alternate reference
field selections except in the opening I/P pair. These fixtures do not
exercise dual-prime or nonzero motion vectors.

VDPAU on the RTX 5070 left the bottom eight luma rows blank at 640×360.
For these four cases the checker decodes the same slices with a 384-line
sequence header through VDPAU and crops to the visible 360 lines. The VA
input keeps its original height. The cropped reference differed from
FFmpeg software decode of the original by at most one sample value on
the RTX 5070 host. The hardware check still requires exact equality.

All 48 frames per GPU matched this reference through native NV12 EGL on
the RTX 5070, GTX 1060 and GTX 760, including the last rows and both
field orders. The cadence check passed on all three. On the RTX 5070,
FFmpeg and GStreamer each submitted 24 fields per clip. GStreamer warned
about a missing forward reference for the opening I/P pair and delivered
all 12 frames per clip to the sink.

## Dual-prime and nonzero field motion

The [MPEG-2 generator](../samples/va/mpeg2.py) writes motion syntax
directly into predicted slices. VA clients pass those slices to the
hardware through VLD. The driver already forwards the picture structure,
field order, frame prediction flag and motion-vector range codes.

Each mode has top-field-first and bottom-field-first clips. Each clip
contains four groups of three displayed frames at 640×360. The dual-prime
groups use consecutive P pictures without intervening B pictures.

| Clip prefix | Prediction in the generated slices |
|---|---|
| `frame-dual` | Dual-prime P frames with both signs of horizontal and vertical differential motion |
| `field-dual` | Dual-prime P fields following an I/I pair |
| `frame-mv` | Two field vectors per P-frame macroblock |
| `field-mv` | One field vector per direction in P and bidirectionally predicted B fields |
| `field-16x8` | Independent upper and lower partitions per direction in P and B fields |

A separate bitstream check verified the motion type and nonzero vectors
in all 7,680 predicted macroblocks per clip. Horizontal vectors switch
from +1 to −1 half-sample unit halfway across each slice. Vertical vectors
use ±2 or ±1 half-sample units. The fixtures use `f_code = 1`, leaving
larger ranges and predictor wraparound untested.

Run `meson test -C build/backend regression-mpeg2-tools`
with a matching VDPAU display. The same ten clips matched VDPAU exactly
on the RTX 5070 (620.85.02), GTX 1060 and GTX 760 (470.256.02), including
both visible NV12 planes and all 120 frames per GPU. The cadence probe
confirmed field order. Separate field pictures use the cropped reference
described above. On the RTX 5070 host, the largest absolute difference
between VDPAU and software FFmpeg was one sample level across all ten
clips. The exact hardware comparison retains zero tolerance.

On the RTX 5070, FFmpeg and GStreamer each submitted 12 pictures per
frame-coded clip and 24 per field-coded clip. GStreamer delivered 120
frames across the ten clips.

## Motion-vector limits and predictor wraparound

The [generator](../samples/va/mpeg2.py) writes forward P and bidirectional
B macroblocks with separate horizontal and vertical range codes. Each
three-frame group changes the codes. Each slice starts with zero predictors.
For a component with range code `f`, let `L = 16 << (f - 1)` in half-sample
units. The encoder reduces the vector difference to `[-L, L-1]` before
writing its magnitude, sign and residual. See [H.262, Tables 7-8, 8-8
and B-10](https://www.itu.int/rec/dologin_pub.asp?id=T-REC-H.262-200002-S%21%21PDF-E&lang=e&type=items).

Each row below has top-field-first and bottom-field-first variants. A
separate slice readback checked all 61,440 predicted macroblocks across
the six streams. The ranges in the table reached both signed endpoints
and crossed the boundary in both directions.

| Clip prefix | Dimensions | Horizontal `f_code` wrap | Vertical `f_code` wrap |
|---|---|---|---|
| `field-wrap` | 640×360 | 1–6 | 1–4 |
| `frame-wrap640` | 640×360 | 1–6 | 1–5 |
| `frame-wrap1280` | 1280×360 | 7–8 | 1–5 |

The smaller ranges alternate between the two endpoints in adjacent
macroblocks. For horizontal code 8, the wide stream instead crosses from
+2047 to −2 near the left edge and −2048 to 0 near the right edge. This
keeps the reference blocks inside the picture. Horizontal code 9 reached
±2528 half-sample units (±1264 pixels) without reaching the wrap boundary.

The RTX 5070 (620.85.02), GTX 1060 and GTX 760 (470.256.02) each matched
all 72 frames through native NV12 EGL against VDPAU, with the expected
field order. The separate-field cases use the padded VDPAU reference
described above. On the RTX 5070 host, software FFmpeg differed from the
reference by at most one sample level. FFmpeg and GStreamer each submitted
12 pictures per frame-coded clip and 24 per field-coded clip. GStreamer
delivered 72 frames to the sink.

### R470 wraparound follow-up

Lower priority. The 2026-12-30 regression with FFmpeg 9.0.3 and driver
470.256.02 did not reproduce the earlier pass for `frame-wrap1280-bff.m2v`
and `frame-wrap1280-tff.m2v`. Both clips first differed at frame 1, luma
byte 0 (expected 126, got 190) on the GTX 1060 and GTX 760 across all
six presentation routes with both `110f7f5` and `8860446`. The other 44
MPEG-2 tool clips passed on every route. The RTX 5070 with FFmpeg 8.1.4
and driver 620.85.02 matched VDPAU on both remote bitstreams. The cause
remains open.

## Repeat-first-field and pulldown

The [generator](../samples/va/mpeg2.py) encodes one 12-picture GOP at
24000/1001 frames per second. It uses each picture's `temporal_reference`
to apply the cadence in display order across reordered I, P and B pictures.
All five clips share the same compressed slices.

- `pulldown-32-{tff,bff}` and `pulldown-23-{tff,bff}` signal an interlaced
  sequence at 30000/1001 with progressive frame pictures. Each repeated
  first field changes which field comes first in the next picture.
  Each clip spans 30 field periods. For example, the first four pictures
  of `pulldown-32-tff` display as `TBT BT BTB TB`.
- `repeat-progressive` keeps the progressive sequence and cycles through
  one, two and three frame periods per picture. FFmpeg reports
  `repeat_pict` values of 0, 2 and 4 for 24 frame periods in total.

Run `meson test -C build/backend regression-mpeg2-tools`
with matching libavutil headers and a VDPAU display. The checker compares
12 decoded images per clip against VDPAU. The [cadence probe](../tests/va_cadence.c)
also records the progressive/interlaced flag, top-field-first bit and
`repeat_pict` after DRM PRIME export. The test compares each picture
against an explicit expected cycle. The player schedules repeats from
these flags. The test does not measure physical display timing.

The RTX 5070 (620.85.02), GTX 1060 and GTX 760 (470.256.02) each matched
all 60 pictures exactly through native NV12 EGL and passed every cadence
check. On the RTX 5070 host, the largest difference from software FFmpeg
was three sample levels. FFmpeg and GStreamer each submitted 12 pictures
per clip through VA. GStreamer delivered all 60 buffers to the sink.

## Transport stream and reference handling

The TS parser selects the first video PES PID, checks continuity, and strips transport headers, adaptation fields, and PES headers. It uses MPEG-2 start codes to parse sequence headers, picture coding extensions, quantization matrix updates, and slices. The decoder populates NVIDIA's `nvdec_mpeg2_pic_s` directly from the local `nvdec_drv.h` and uses compile-time checks for the captured firmware ABI. The prototype supports 640×360 progressive 4:2:0 frame pictures in a 188-byte-packet TS. It rejects field pictures, repeat-first-field output, and other dimensions.

Three surfaces hold the new output and the two reference pictures. P-pictures use the latest I/P anchor for forward prediction. B-pictures use the older and newer anchors in forward and backward slots, respectively. When a new I/P anchor arrives, the previous one is ready to write. B-pictures are then written as they decode. End of stream flushes the last pending anchor. Each picture waits on a monotonically increasing NVDEC semaphore value before its command or input buffers can be reused.

The bind failure came from providing a 256-byte buffer for the class-inferred channel allocation parameters. RM consumed the full 376-byte `NV_CHANNEL_ALLOC_PARAMS` block. With all 376 bytes available and initialized, channel bind and both semaphore tests passed. The standalone probe uses one RM client on this path.

After installing the new picture, bitstream, and output mappings, send device control `0x0080180c` with dwords `{0, 1}` before submitting the picture. The first replay attempt omitted this control and the kernel reported an NVDEC PTE read fault at the picture descriptor VA. With invalidation, the NVDEC completion semaphore released and the expected bytes were present.

The standalone `--mpeg2` file dump detiles the progressive KBL layout into packed NV12 on the CPU. Each 64-byte-wide, 16-row block contains two 512-byte GOBs. Luma GOBs use 8-byte tile rows, and interleaved UV GOBs use 16-byte tile rows. The program writes 360 luma rows from plane offset zero and 180 UV rows from offset `0x3c000`. This diagnostic file path runs separately from the GPU-only preview.

## Directly share the MPEG-2 decode and reference surface

On the RTX 5070 with driver 615.78.08, the MPEG-2 firmware can write a progressive block-linear NV12 surface that it can subsequently read for motion compensation. The decisive setting is the MPEG-2 picture's `output_memory_layout`. The earlier tile/GOB sweep held it at the VDPAU value of 1, which produces separate even and odd row regions.

Use the following settings in `nvdec_mpeg2_pic_s` for the progressive 640×360 sample:

| Field | Value |
|---|---|
| `tileFormat` | 1 (KBL) |
| `gob_height` | 0 (two GOBs per block) |
| `output_memory_layout` | 0 |
| `ref_memory_layout[0]`, `ref_memory_layout[1]` | 0, 0 when the reference surfaces use this layout |
| `picture_structure` | 3 (frame) |
| Luma and chroma pitches | 640 bytes |
| `luma_frame_offset`, `chroma_frame_offset` | `0`, `0x3c0` in units of 256 bytes |

Keep the setup, stream and GPU-address methods unchanged. The two plane methods still take the same base GPU VA for each surface. For a predicted picture, the reference methods point to the original decode allocations. Neither plane needs even/odd row weaving with layout 0. Changing the field offsets alone while using layout 1 did not produce this result.

The preview allocates each NVDEC surface as class `NV01_MEMORY_LOCAL_USER` in VRAM. The 640×360 layout uses `0x5a000` bytes, with the allocation rounded up to `0x60000` for the 64 KiB-aligned DRM import. Each RM allocation is mapped into the decoder's GPU VA and exported through NVIDIA DRM:

1. Match the render node to the selected RM GPU's PCI address. Query NVIDIA DRM with `DRM_IOCTL_NVIDIA_GET_DEV_INFO`. Require `supports_alloc` and a matching GPU ID. Read the sector layout, page-kind generation and generic page kind for the modifier.
2. Attach the GPU ID to a fresh NVIDIA control fd with `ATTACH_GPUS_TO_FD`. Export the existing RM memory object to that fd using [the root Unix export control](rm-kernel-api.md#sharing-a-vram-object-with-drm).
3. Import that handle into NVIDIA DRM with `DRM_IOCTL_NVIDIA_GEM_IMPORT_NVKMS_MEMORY`, using 10 GOBs per row and two GOBs per block in Y. Set `mem_size=0x60000`. Use block-linear `surfaceParams`, `pitchInBlocks=10`, `log2GobsPerBlock.y=1`, and the exported RM fd as `memFd` in `NvKmsKapiPrivImportMemoryParams`. Export the GEM handle with `DRM_IOCTL_PRIME_HANDLE_TO_FD`, close the GEM handle after PRIME export, and keep the RM export fd and PRIME fd through preview teardown. [NVIDIA DRM ioctl ABI](../open-gpu-kernel-modules/kernel-open/nvidia-drm/nv_drm_common_ioctl.h) · [NvKms import layout](../open-gpu-kernel-modules/src/nvidia-modeset/kapi/interface/nvkms-kapi-private.h)

These operations create handles for the original VRAM allocation. EGL imports one DMA-BUF fd per picture using the following layout:

| DMA-BUF image attribute | Value |
|---|---|
| FourCC and dimensions | `DRM_FORMAT_NV12`, 640×360 |
| Both plane modifiers | `DRM_FORMAT_MOD_NVIDIA_BLOCK_LINEAR_2D(0, 1, 2, 6, 1)` = `0x0300000000606011` |
| Y plane | Offset 0, pitch 640 |
| UV plane | Offset `0x3c000` (245,760), pitch 640 |

The driver advertises this modifier for NV12 external-texture sampling. The preview waits on the NVDEC fence before sampling and prevents overwrite until GL sampling completes. Only `--verify` allocates a separate linear system-memory buffer for the independent VDPAU reference. Earlier tests found that a raw RM DMA-BUF export of local VRAM failed EGL import. Wrapping the existing RM object through NVIDIA DRM resolves that failure. This path was tested for EGL sampling and display. [DRM NVIDIA block-linear modifier definition](https://github.com/torvalds/linux/blob/master/include/uapi/drm/drm_fourcc.h) · [EGL DMA-BUF modifiers](https://registry.khronos.org/EGL/extensions/EXT/EGL_EXT_image_dma_buf_import_modifiers.txt)

The headless progressive-layout probe matched all 300 original MPEG-2 NV12 frames and all 36 frames of the I/P/B stream byte for byte against VDPAU, confirming that native reference reads work with this layout. The direct EGL probe used the same three allocations for decode, references and display. All 300 rendered frames of the sample and all 36 rendered I/P/B frames matched the RGBA produced by importing the corresponding VDPAU reference. The regular preview now uses this direct-import path.

A separate Vulkan Video capability query on this card reports that H.264 Main progressive 8-bit 4:2:0 can share its decode output and DPB in one sampled image. The same combined usage passed the DMA-BUF image-format query with NVIDIA DRM modifiers ending in `6011` through `6015`. This is a driver capability report for H.264. The MPEG-2 result above came from raw RM submissions and EGL rendering. [Vulkan decode output and DPB capabilities](https://docs.vulkan.org/spec/latest/chapters/videocoding.html)

## Present decoded frames through DMA-BUF

The former compatibility application imported the three decode surfaces into EGL and compared frames in display order. The compatibility executable has been removed. Generate the fixtures and run the current VA-API check instead:

```sh
./fetch-nvidia.sh
meson setup build -Dtest_groups=regression
meson test -C build --suite regression-mpeg2
```

Meson generates the two MPEG-2 streams and their VDPAU references on demand.
Reference generation needs a working VDPAU display.

The original standalone X11 preview used a GL fence per surface to gate NVDEC overwrite and paced playback at 30 fps. The current offscreen comparison reads the rendered differences back before surface reuse.

An independent RM surface-info query reported the video-memory aperture for all three allocations. The ordinary playback trace showed GPU VA mappings for the three decode surfaces and no CPU mappings for them. The VRAM-backed direct preview matched VDPAU RGBA pixel for pixel for the 300-frame SMPTE sample, the 36-frame I/P/B variant, and all 120 frames of the new moving fixture. The moving stream contains 9 I-, 32 P-, and 79 B-pictures, and its 120 VDPAU reference frames are distinct. Its separate packed NV12 file dump also matched VDPAU byte for byte.

Generate the moving fixture with the following command.

```sh
ffmpeg -nostdin -f lavfi -i 'testsrc2=size=640x360:rate=30' \
    -frames:v 120 -c:v mpeg2video -pix_fmt yuv420p -g 15 -bf 2 -q:v 5 \
    -f mpegts samples/testsrc2_mpeg2.ts
```

### What the tile-format trials established

On the RTX 5070 with driver 615.78.08, the first I-picture was tested with all 15 combinations of `tileFormat=0..2` and `gob_height=0..4`. Each field region was padded to the selected block height. The test used the raw decoded allocation and compared the reconstructed Y and UV planes against the VDPAU frame.

- `tileFormat=1` (KBL) matched byte for byte for every `gob_height` once the even and odd rows were read from separate field regions. The GOB stacks were 2, 4, 8, 16, and 32 GOBs tall, respectively. For this packing, the corresponding DRM block-height exponent would be `h = gob_height + 1`.
- `tileFormat=2` produced the same bytes as KBL for every tested GOB height. `tileFormat=0` changed the byte layout. Neither pitch-linear nor the tested progressive NVIDIA block-linear interpretations of its output matched the reference.
- A second sweep with the bottom-field offsets set equal to the top-field offsets did not produce a valid progressive NV12 frame. The NVIDIA DRM modifier describes tiling, sector layout and page kind, but its block-height field cannot express the separation of even and odd rows into distinct regions.

The sweep used `output_memory_layout=1`. The direct-sharing probe above found a progressive layout by setting that field to 0. [NVIDIA MPEG-2 descriptor](https://github.com/NVIDIA/open-gpu-doc/blob/master/classes/video/nvdec_drv.h) · [Linux DRM NVIDIA modifiers](https://github.com/torvalds/linux/blob/master/include/uapi/drm/drm_fourcc.h)

## CUVID map conversion and reference lifetime

CUVID provides separate decode and output pools. `ulNumDecodeSurfaces` sizes internal decode storage. `ulNumOutputSurfaces` limits the number of simultaneously mapped postprocessed frames. `cuvidMapVideoFrame` converts into an available output surface, and `cuvidUnmapVideoFrame` releases that output slot for reuse. [NVIDIA NVDEC programming guide](https://docs.nvidia.com/video-technologies/video-codec-sdk/13.1/nvdec-video-decoder-api-prog-guide/index.html#preparing-the-decoded-frame-for-further-processing)

On the RTX 5070, a batch GDB trace of the host's `libnvcuvid.so.615.78.08` showed one CUDA launch within each progressive MPEG-2 `cuvidMapVideoFrame64` call. The kernel, identified through `cuModuleGetFunction`, was named `ConvertNV24toNV12`. The first two device-pointer arguments changed with the decode picture and were separated by `0x3c000`, matching the luma-to-chroma offset of the RM MPEG-2 trace. The third device-pointer argument equaled the returned CUDA pointer. That pointer was reused across all observed sequential maps after each unmap. The output pitch was 1024 bytes for the 640×360 sample. The kernel name alone does not identify the public pixel format of the source.

| Decode picture index | Kernel source luma | Kernel source chroma | Kernel destination and mapped pointer |
|---|---:|---:|---:|
| 0 | `0x20000000` | `0x2003c000` | `0x207428000` |
| 1 | `0x2005a000` | `0x20096000` | `0x207428000` |
| 2 | `0x200b4000` | `0x200f0000` | `0x207428000` |
| 3 | `0x2010e000` | `0x2014a000` | `0x207428000` |

To reproduce, run the following under GDB and trace `cuvidMapVideoFrame64`, `cuvidUnmapVideoFrame64`, `cuModuleGetFunction`, and `cuLaunchKernel`. For this build, the exported map wrapper is at ELF offset `0x1a670`, its dispatch thunk is at `0x32570`, the runtime implementation target was `0x38440`, and the CUDA launch call was at `0x9750b`. The installed ELF SHA-256 was `6a3595cd70645bf07cf4af5a91d709d1a91bc940dd8cb0a82868ca8be0967a5e`.

```sh
gdb --args ffmpeg -nostdin -hide_banner -v error \
    -c:v mpeg2_cuvid -i samples/smptebars_mpeg2.ts -an -frames:v 5 -f null -
```

The `nvidia-vaapi-driver` implementation requests one CUVID output slot, maps a decoded picture, copies the planes from the mapped CUDA pointer into its separately exported backing image, and unmaps the CUVID output. The direct backend keeps a backing image attached to each VA surface it resolves, so this implementation can retain both a native decode picture and an exported representation of the same frame. That overlap comes from its resolve and surface lifetime policy. CUVID's single reusable intermediate adds one surface rather than a second decode pool. [VA resolve loop](https://github.com/elFarto/nvidia-vaapi-driver/blob/443050726fdb30888a2ced1cea1c5d036ea3b15c/src/vabackend.c#L840) · [Direct backing image and copy](https://github.com/elFarto/nvidia-vaapi-driver/blob/443050726fdb30888a2ced1cea1c5d036ea3b15c/src/direct/direct-export-buf.c#L1073)

The kernel-only preview avoids the mapped CUVID intermediate and presents the native decode surface itself. An asynchronous consumer can retain that shared surface across decode and presentation. Where an incompatible output layout requires a copy, the two pools have independent lifetimes:

- Retain each native decode surface until the codec has released it as a reference and any pending conversion or display-order read has completed.
- Materialize an exportable image when a consumer actually needs one. Keep it valid for that picture until every consumer releases it. An fd remaining open establishes an allocation lifetime. Safe overwrite also requires consumer completion and permission to reuse that image.
- Reuse output buffers according to the number of presentations held in flight. A picture held both as a reference and for presentation can occupy both pools temporarily. A reference-only picture needs no exported twin. A VA-API implementation must also preserve the image for live exported surface generations and support a later export of any picture it is required to retain.

For 3840×2160 8-bit NV12, an unpadded frame is about 11.9 MiB. Pooling reduces the number of resident copies independently of codec reference count. Fusing detile and output into one pass removes a full-frame read and write compared with the two-pass CUVID-to-export sequence.

The firmware header also exposes `displayPara.enableTFOutput` and NVDEC methods for distinct display luma and chroma addresses. They are candidates for an additional output written by the decoder itself. The observed CUVID path still dispatched a CUDA kernel, and this trace does not establish a usable NVDEC display-output format for this MPEG-2 mode. [Firmware display parameters](../open-gpu-doc/classes/video/nvdec_drv.h#L831) · [NVDEC display-buffer methods](../open-gpu-doc/classes/video/clc9b0.h#L176)

## VDPAU trace details

The [RM kernel ABI](rm-kernel-api.md) and [GPU initialization guide](gpu-initialization.md) give the standalone setup sequence. The following handles and VAs are examples from one successful session. Use the handles and addresses of the objects in the current RM client.

1. Open `/dev/nvidiactl` and `/dev/nvidia0`, register the GPU fd against the control fd, and allocate the RM client, device (`0x0080`), and subdevice (`0x2080`). The traced device had a second RM client's handle in `NV0080_ALLOC_PARAMETERS.hClientShare`. Keep the shared VA ownership and the client used for channel allocation consistent.
2. Allocate device memory-virtual object `0x0070`, and subdevice USERMODE object `0xc661`. CPU-map the USERMODE aperture. Allocate a system-memory error notifier with a `0x0002` context-DMA object, GPU-visible system memory for the pushbuffer/ring, and local-user memory for USERD. The trace mapped the 64 KiB pushbuffer into a `0x50a0` virtual allocation and CPU-mapped the same backing store.
3. Allocate a device-child GPFIFO channel with `NV_ESC_RM_ALLOC` (`0x2b`), class `0xca6f`. The trace used `hObjectError=0x3f`, `hObjectBuffer=2`, `gpFifoOffset=0x120051000`, 64 ring entries, `hUserdMemory[0]=0x42`, and `engineType=0x13` (NVDEC0). The parameter offsets on this build are respectively `0x00, 0x04, 0x08, 0x10, 0x24, 0x88`. Bind it with RM control `0xa06f0104` and a 32-bit engine type, then schedule with `0xa06f0103` and bytes `01 00 00`. CPU-map USERD. Set the work-submit notification index to 3 with `0xc36f010a`, then obtain the 32-bit token with `0xc36f0108`.
4. Allocate a **channel-child** NVDEC object with `NV_ESC_RM_ALLOC`, class `0xcfb0`. The successful trace allocated handle `0x62` under channel `0x43`. The outer allocation supplied `paramsSize=0` and a pointer to three little-endian dwords `{12, 0, 0}`, representing size, prohibit-multiple-instances, and engine instance. Control `0x906f0101` on the channel takes four dwords `{nvdecHandle, 0, 0, 0}` and returned `{0x62, 0xcfb0, 0xcfb0, 0x13}`. Use the returned second dword for GPU `SET_OBJECT`.
5. Submit the observed initialization packets on subchannel 2: `20014000 0000cfb0` (bind object), `20014080 00000001` (application ID MPEG-1/2), `20014081 0fffffff` (watchdog timer).

The two controls previously listed as decoder candidates are `0x2080200a` (`NV2080_CTRL_CMD_PERF_BOOST`) and `0x0080180c` (`NV0080_CTRL_CMD_DMA_INVALIDATE_TLB`). The latter was issued during memory setup. The public kernel headers identify these controls and the GPFIFO channel allocation fields. [NVIDIA open kernel modules](https://github.com/NVIDIA/open-gpu-kernel-modules/tree/main/src/common/sdk/nvidia/inc)

### Captured VDPAU picture buffers

All NVDEC buffer method arguments shown below are GPU virtual addresses divided by 256. Keep the GPU address 256-byte aligned and the mapping valid through completion. Semaphore addresses and the address in the GPFIFO entry are byte addresses.

- **Firmware descriptor.** Fill `nvdec_mpeg2_pic_s` for one parsed picture. The relevant x86-64 offsets were confirmed against the first picture dump. The library copies `0x158` bytes on this path (`0x407cf`–`0x4080a`), with the next buffer at `+0x200`. Populate the stream length and slice count, coded dimensions, picture structure and coding type, MPEG-2 picture coding extension fields, four `f_code` values, surface layout and pitches, and both 64-byte quantization matrices. The captured default intra matrix starts `08 10 13 16 1a 1b 1d 22` in raster order, and the non-intra matrix is all `0x10`. [NVIDIA firmware descriptor definitions](https://github.com/NVIDIA/open-gpu-doc/blob/master/classes/video/nvdec_drv.h)
- **Bitstream.** Concatenate the picture's slice bytes, including the `00 00 01 xx` slice start codes. The first buffer starts with `00 00 01 01`. The slice payload was `0x2148` bytes and NVIDIA appended 16 bytes `00 00 01 b7 00 00 00 00 00 00 01 b7 00 00 00 00`. The descriptor's length `0x2158` includes that suffix. The library copies input fragments at `0x40850` and adds the suffix at `0x40885`.
- **Slice offsets.** Write little-endian 32-bit byte offsets relative to the start of the bitstream, one per slice, followed by a sentinel at the end of the slice payload, before the suffix. The I-picture has 23 slices. The first three offsets are `0, 322, 644` and the sentinel is 8520. All 23 entries point at MPEG-2 slice start codes. The complete table, including its final sentinel, is `0, 322, 644, 966, 1288, 1610, 1932, 2254, 2576, 2898, 3220, 3542, 3864, 4186, 4508, 4830, 5165, 6840, 7120, 7400, 7680, 7960, 8240, 8520`. The scan and table writes are visible at `0x408c0` and `0x40f48`.
- **Surface.** The first destination was class `0x0040` local-user memory, mapped into the device VA with length `0x5a000` and flags `0x80000100`. Both plane methods receive the same allocation base. The firmware descriptor supplies the plane offsets and pitches. The captured layout byte was `1` (KBL in the firmware header), and the luma and chroma pitches were both 640. The frame chroma offset was `0x3c0` in 256-byte units, corresponding to 245,760 bytes from the surface base. Preserve a compatible GPU layout for decode and references. The trace contains additional graphics-channel work for initialization and readback, so the CPU-visible NV12 dump came through VDPAU's readback path.
- **References.** Surface slot 0 is the destination. Slots 1 and 2 were filled with the destination VA on the I-picture. On the next P-picture, both referenced the previous output allocation. Retain reference allocations for as long as the decoder can read them. The B-picture reference order was validated separately with the I/P/B stream above. Field-picture handling remains outside the prototype.

| Descriptor offset | Captured I-picture value |
|---|---|
| `0x48, 0x4c` | Stream length `0x2158`, 23 slices |
| `0x54, 0x56` | Width 640, height 360 |
| `0x58, 0x59` | Frame picture (3), I-picture (1) |
| `0x5e` | Surface layout byte `1` |
| `0x60` | Four `f_code` bytes, all 15 |
| `0x64, 0x66` | Macroblock dimensions 40×23 |
| `0x68, 0x6c` | Both pitches `0x280` |
| `0x70`–`0x84` | Luma top/bottom/frame `{0, 0x1e0, 0}`, chroma top/bottom/frame `{0x3c0, 0x4b0, 0x3c0}` |
| `0x8c` | Output memory layout `1` |
| `0xa8, 0xe8` | Intra and non-intra quantization matrices |
| `0x128, 0x12c` | Forward and backward reference layouts, both `1` |

VDPAU used four rotating input slots. The descriptor/slice backing object (handle `0x3c`) had VA `0x12002a000`, length `0x4400`, slot stride `0x1100`, and slice-table offset `0x200`. The bitstream object (handle `0x3d`) had VA `0x1211a0000`, length `0x2b2000`, and stride `0xac800`. A single in-flight picture only needs one set of buffers. Wait for completion and the end of any surface consumer's use before recycling a slot.

### Captured VDPAU I-picture command stream

Each row is a packet. For incrementing packets, the header is `0x20000000 | (count << 16) | (subchannel << 13) | (method_byte_offset >> 2)`. Host semaphore methods work on the channel even when submitted with subchannel 4 as below. NVDEC methods use subchannel 2. Method names were matched to the published C9B0 interface by byte offset and checked against the CFB0 trace. [NVIDIA NVDEC method definitions](https://github.com/NVIDIA/open-gpu-doc/blob/master/classes/video/clc9b0.h)

| Header | Payload dwords | Meaning |
|---|---|---|
| `20058017` | `20003000 00000001 00000000 00000000 00001000` | Host semaphore acquire at the per-slot sync VA, with expected payload 0 for first use |
| `20014100` | `000020d1` | `SET_CONTROL_PARAMS`, MPEG-2, GPU timer, error concealment, error frame index 1, macroblock timer |
| `20014102` | `01211a00` | `SET_IN_BUF_BASE_OFFSET`, bitstream |
| `20014101` | `012002a0` | `SET_DRV_PIC_SETUP_OFFSET`, descriptor |
| `20014104` | `012002a2` | `SET_SLICE_OFFSETS_BUF_OFFSET`, slice offsets |
| `2001410c` / `2001411d` | `01214520` each | Destination luma/chroma (slot 0) |
| `2001410d` / `2001411e` | `01214520` each | Reference slot 1 |
| `2001410e` / `2001411f` | `01214520` each | Reference slot 2 |
| `20014103` | `00000001` | `SET_PICTURE_INDEX`, advances on subsequent pictures |
| `200140c0` | `00000000` | `EXECUTE` (`0x300`) |
| `20034090` | `00000001 20003000 00000001` | NVDEC `SEMAPHORE_A/B/C`, sync VA high/low followed by payload |
| `200140c1` | `00000001` | `SEMAPHORE_D`, release four-word structure |
| `20034090` | `00000001 20063000 00000001` | Address and payload for the separate completion semaphore |
| `200140c1` | `00000101` | Release with awaken enabled |

The engine method emission is in the MPEG-2 path around `0x40925`–`0x40d49`. The semaphore helper is called twice at `0x40d2f` and `0x40d49`. On later uses of a slot the pre-decode acquire payload becomes nonzero and the same slot semaphore receives a new value after execution. For a first-picture reproduction, use initialized GPU-visible semaphore storage and substitute the new addresses into both halves of the packets. Wait with a finite timeout on the completion payload before reading the surface. A release establishes that the engine reached the fence. The captured MPEG-2 packet does not program a separate `SET_NVDEC_STATUS_OFFSET` method. The completion release and byte-for-byte NV12 comparison verify the output for this picture.

### Captured VDPAU GPFIFO entry

At `0x33a1c` and `0x33a3e`, the library stores the low and high dwords of the GPFIFO entry. For the capture's 42 dwords at VA `0x12005001c`, the entry is `2005001c 0000a801`. The low word is the low address with the bottom two bits clear. The high word contains address bits 39:32 and the dword count in bits 30:10. Keep command and ring writes visible before publishing PUT. The path fences at `0x33bf1`; the doorbell helper at `0x33690` stores the new ring index at USERD `+0x8c` and writes the work-submit token to USERMODE `+0x90`. The standalone scaffold fences before USERD publication and before the doorbell. Track GP_GET at USERD `+0x88` to avoid overwriting live ring entries. Channel consumption alone is insufficient for recycling a decoded surface.

## Reproduce the trace

Build `rmtrace.so` as described in the README. On an NVIDIA host with a working X display, run the following. `--hwdec-codecs=all` matters because mpv otherwise decoded this sample in software on the test host.

```sh
RMTRACE_OUT=/tmp/mpeg2-ioctl.log RMTRACE_DEFAULT_PARAMS=152 \
LD_PRELOAD="$PWD/build/rmtrace.so" \
mpv --no-config --no-audio --hwdec=vdpau-copy --hwdec-codecs=all \
    --vo=null --frames=4 samples/smptebars_mpeg2.mp4
```

For pushbuffer capture, run the same mpv command under GDB, using `set environment` for the trace variables in the inferior. Catch `load libvdpau_nvidia`, run, then compute `$base = (char *)&vdp_imp_device_create_x11 - 0x14220`. These offsets apply to the repository ELF and the byte-identical installed library (SHA-256 `88693ff5908cb3010e7927061077ac8580dded9374ba5b4b96ad35dce690d210`).

| Breakpoint | Read before resuming |
|---|---|
| `$base+0x33a1c` | Pushbuffer CPU pointer `*(char **)($r14+0x58) + (unsigned int)$r15`, GPU VA `*(unsigned long *)($r14+0x68) + (unsigned int)$r15`, count `((unsigned int)$r12 - (unsigned int)$r15)/4`. Dump that many dwords. Look for the NVDEC object bind and frame packets on the same pushbuffer. |
| `$base+0x40925` | Slot `*(unsigned int *)($rbp-0x1d0)`. Descriptor/slice CPU slot base `*(char **)($r15+0x40) + slot * *(unsigned int *)($r15+0x68)`. Add the dword offsets at `$r15+0x54` and `$r15+0x5c` respectively. Bitstream CPU pointer `*(char **)($r15+0x90) + slot * *(unsigned int *)($r15+0xa0)`. |

In the ioctl log, join the GPU and CPU mappings by RM memory handle. The 64-byte `RM_MAP_MEMORY_DMA` reply contains the returned GPU VA at byte `0x30`. `RM_MAP_MEMORY` followed by `mmap` identifies the CPU mapping. `rmtrace` records these ioctls, while the breakpoints capture the actual stores' inputs. The debugger and VDPAU are only measurement tools. The RM device fds, mappings, and packets above are the interfaces a direct implementation needs.

## Recovery at a closed GOP

Run the following from the repository root to generate the damaged streams
and check same-context recovery. The final two arguments select the NVIDIA
minor and a directory for generated streams and per-case logs.

```sh
python3 tests/check-va-mpeg2-recovery.py build/backend /dev/dri/renderD128 0 build/mpeg2-recovery
```

The checker removes a slice, leaves an empty slice, truncates a slice
payload, or interrupts a GOP mid-slice before appending a clean closed
GOP. FFmpeg downloaded NV12 from the selected VA context on the RTX 5070,
GTX 1060 and GTX 760. For each fault, all eight frames of the final GOP
matched a clean decode on the same GPU by checksum. A separate mid-slice
EOF case terminated on every card and preserved the eight complete prefix
frames. Comparisons exclude the damaged GOP, whose concealment can vary.
