# Direct VP8 decode and EGL import

The former compatibility suite generated a moving 640×360 VP8 version 0 IVF
stream from `testsrc2` using libvpx: one keyframe and eleven inter frames. The
compatibility executable has been removed; its fixture remains in
`build/tests/fixtures` for the current VA checks under
[VA-API on RTX 5070](#va-api-on-rtx-5070). [Fixture generator](../tests/fixtures/media.py) · [VP8 bitstream specification](https://www.rfc-editor.org/rfc/rfc6386.html)

```sh
meson setup --reconfigure build -Dtest_groups=regression
meson test -C build --suite regression-vp8
```

## Submission and state on CFB0

1. Initialize a CFB0 decode channel and select VP8 application 5. Allocate coherent scratch for the picture descriptor, bitstream and firmware status. Allocate a separate 64 KiB VRAM object for probabilities and history. [GPU initialization](gpu-initialization.md) · [NVDEC methods](../open-gpu-doc/classes/video/clc9b0.h)
2. Seed the start of the context from the VP8 defaults. Pack 96 coefficient records of 11 bytes with one zero byte each, then four luma-mode bytes, three chroma-mode bytes plus one zero, and two motion-vector records of 19 bytes plus one zero each. The seed occupies `0x4b0` bytes. Bind it with `VP8_SET_PROB_DATA_OFFSET`. Keep the context alive across submissions so firmware can carry probability state between pictures. Bind `SET_HISTORY_OFFSET` to context offset `0x4b00` with `HistBufferSize` set to `0x50` units of 256 bytes. [VP8 implementation](../src/va/nvdec/vp8_nvdec.c)
3. Write `nvdec_vp8_pic_s` with the parsed frame type, VP8 version and first partition size. The descriptor uses macroblock-aligned height 368. Start the input at the first compressed partition by skipping the 10-byte keyframe or 3-byte inter-frame uncompressed header. Set `VLDBufferSize` to the full packet size and zero the corresponding bytes at the end of the submitted buffer. [Firmware descriptor](../open-gpu-doc/classes/video/nvdec_drv.h#L1298)
4. Program the luma and chroma addresses for GOLDEN, ALTREF, LAST and current, in that order. Choose an output slot outside the retained reference set for an inter picture. Submit and wait for the semaphore, then check the firmware error fields and count of correctly decoded macroblocks. Update the slot bindings using the header's reference copy and refresh flags. A keyframe assigns all three references to the new reconstruction. [libvpx reference update order](https://chromium.googlesource.com/webm/libvpx/+/refs/heads/main/vp8/decoder/onyxd_if.c#218)

## Native NV12 display

The picture descriptor uses KBL, `gob_height = 0` and progressive output and reference layouts. Display uses the same VRAM objects, exported through NVIDIA DRM PRIME and imported as native NV12 in EGL with modifier `0x0300000000606011`. Both planes have pitch 640, with luma at offset zero and chroma at `0x3c000`. EGL uses the visible 640×360 dimensions. The comparison finishes before the output slot can be reused. [DMA-BUF export](../src/va/drm/dmabuf.c) · [EGL comparison](../tests/va_mpeg2_egl.c)

On a GeForce RTX 5070 with driver 615.78.08, all 12 frames matched the EGL rendering of the libvpx reference with zero differing RGB pixels. The direct decode and display use no surface resolve, conversion copy or CPU detiling. Verification reads back the rendered RGB result.

The original compatibility fixture covered displayed, unscaled 640×360 version 0 frames with one token partition and segmentation disabled. [Codec coverage matrix](nvdec-codec-coverage.md)

## VA-API on RTX 5070

The [VA frontend](../src/va/va/decode/vp8.c) accepts versions 0–3 in
`VAPictureParameterBufferVP8`, optional probability and IQ matrix buffers,
one `VASliceParameterBufferVP8` and one slice-data buffer. FFmpeg removes the
10-byte keyframe or 3-byte inter-frame uncompressed header before submission.
Chromium keeps the full frame size in `slice_data_size` and sets
`slice_data_offset` to that header length; the frontend accepts both forms.
It keeps the supplied compressed partitions in place and appends the same
number of zero bytes at the end of the buffer, so the descriptor's
`VLDBufferSize` covers the complete frame. It derives `firstPartSize` as
`partition_size[0] + ceil(macroblock_offset / 8)` and validates the control
and token partition sizes for one, two, four or eight token partitions. For
an inter picture it requires LAST, GOLDEN and ALTREF surfaces, which the
backend binds at offsets 2, 0 and 1 respectively. A keyframe ignores the
supplied reference IDs and binds all three reference offsets to the new
reconstruction.

The [NVDEC backend](../src/va/nvdec/vp8_nvdec.c) seeds the 0x4b0-byte
probability table once in a decoder-owned VRAM context and keeps it across
pictures. The context covers VP8's 4096-pixel maximum width:
`0x4b00 + (4096 / 8) * 256 = 0x24b00` bytes. `VP8_SET_PROB_DATA_OFFSET`
points at offset zero and `SET_HISTORY_OFFSET` at offset 0x4b00.
`HistBufferSize` is `FrameWidth / 8` 256-byte units, matching libnvcuvid
(the old fixed value 0x50 only matched 640-pixel streams). The descriptor
uses macroblock-aligned dimensions, KBL with `gob_height = 0`, pitch divided
by 16 in `FrameStride`, and half-plane offsets in 256-byte units. Luma and
chroma methods use the plane bases directly, so the descriptor's chroma top
and frame offsets stay zero. The frontend rejects reserved version values
4–7. VP8 submission is asynchronous: each job owns its input workspace and
pins the probability/history context, which NVDEC updates in submission
order. No host worker is required. The RTX 5070 VA-API suite was rechecked
with asynchronous submission enabled.

Firmware status normally reports the full macroblock count. Retirement
accepts `slice_header_error_code == 0`, at least one correctly decoded
macroblock, `mbs_correctly_decoded + mbs_in_error == expected`, and either
`error_status == 0` with no error macroblocks or `error_status` 40 or 42.
Other status values, zero decoded macroblocks (including the forced GP106
attempt) and slice-header errors fail with `-EIO`.

## Packet loss and keyframe recovery

The [recovery check](../tests/check-va-vp8-recovery.py) encodes a 24-frame
398×258 version 0 stream with GOP 8, four token partitions and
`-error-resilient default+partitions`. It parses the compressed header of
every frame to verify version 0, four token partitions and keyframes at
frames 0, 8 and 16. It compares native NV12 EGL output with libvpx and
expects exact frames outside the damaged GOP:

| Variant | Output frames | Mismatching output frames | Exact recovery |
| --- | --- | --- | --- |
| intact control | 24 | none | all 24 frames |
| drop frame 4 packet | 23 | 4–6 (original frames 5–7) | output 7 = original keyframe 8 |
| drop frame 7 packet | 23 | none | all 23 frames |
| remove entire last token partition of frame 4 | 23 | 4–6 (original frames 5–7) | output 7 = original keyframe 8 |
| zero last token partition of frame 4 | 24 | 4–7 | frame 8 through 23 |
| truncate last token partition of frame 4 | 24 | 4–7 | frame 8 through 23 |
| zero first token partition of frame 4 | 24 | 4–7 | frame 8 through 23 |

For the dropped-frame cases the reference is the clean raw stream with the
same packet removed. Removing the entire final token partition also made FFmpeg report `Invalid partitions` and omit frame 4. For the zeroed last partition, firmware reported
`error_status = 42`, `mbs_correctly_decoded = 425`, `mbs_in_error = 0` and
no slice-header error. Only the first nine macroblock rows were updated;
the remaining destination rows kept prior surface contents. libnvcuvid
accepted the same picture: its reused surface retained the corresponding
earlier frame there, while the fresh VA surface was zero. Both still resume
exactly at keyframe 8. Truncating the last partition to half length reported
`error_status = 40`, `mbs_correctly_decoded = 294` and `mbs_in_error = 131`,
and its concealed output matched CUVID byte for byte before recovering at
keyframe 8. Zeroing the first partition also recovered at keyframe 8.
Earlier trials that corrupted the partition-size table were rejected by
FFmpeg's parser before VA submission; VA then matched the reference with
the dropped packet removed. Run the recovery cases with:

```sh
python3 tests/check-va-vp8-recovery.py build/backend /dev/dri/renderD128 build/vp8-recovery
```

The standard [VP8 check script](../tests/check-va-vp8.sh) runs them after
the intact fixtures.

VP8 availability is filtered by the 8-byte NVDEC capability table returned
by `NV0080_CTRL_CMD_NVDEC_GET_CAPS`. Inspection of libnvcuvid shows that both
470 and 620 require `capsTbl[0]` bit 0 and `capsTbl[4]` bit 2 (`0x04`): the
470 `cuvidGetDecoderCaps` VP8 case checks the derived capability byte, and
the 620 per-NVDEC codec filter reads the same bit. On the RTX 5070
`capBits` is `0100000016000000` (`capsTbl[4] = 0x16`, bit 2 set). The remote
GTX 1060 reports `010000000112dfba` on 470 and `0100000002000000` on 580,
both with bit 2 clear; a forced keyframe reported all 920 macroblocks in
error with firmware status 42. The capability helper is shared through
`src/common/nvdec_caps.h`. CUVID also
reports VP8's maximum as 4096×4096, not 8192×8192.

Run the native EGL comparison after generating the test samples:

```sh
meson test -C build --suite regression-vp8
```

On the RTX 5070 (GB205, driver 620.85.02, modifier
`0x0300000000606011`) all 176 displayed frames matched libvpx exactly across
the 12-frame compatibility fixture, 284×160 and 398×258 non-macroblock
sizes, 640×360 with repeated keyframes, 1920×1080, segmentation with map and
feature updates, 2/4/8 token partitions and a two-pass alternate-reference
stream with hidden frames. The 640×360 fixture also passed with split-plane
exports (`NVD_SPLIT_PLANES=1`) and a padded pre-exported surface pool.
The expanded suite matched all 404 displayed frames in 29 clips on the RTX
5070. The 19 new fixtures cover ordinary inter prediction for versions 1–3
and all four versions with 1, 2, 4 and 8 token partitions at 398×258.
All sixteen resilient streams used libvpx's default error-resilience flag.
The four- and eight-partition cases also enabled independent partitions.
GStreamer header parsing verified the version, partition count and disabled
entropy refresh on every frame of those streams. These comparisons used
intact packets; the recovery check above covers dropped frames and damaged
token partitions. Targeted sign bias and the remaining reference copy
permutations still need dedicated fixtures.
