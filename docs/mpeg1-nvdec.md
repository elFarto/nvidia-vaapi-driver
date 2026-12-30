# Direct MPEG-1 decode and EGL import

MPEG-1 is no longer part of the compatibility suite, and the VA-API driver intentionally does not advertise an MPEG-1 profile. Earlier tests used a 36-frame, 640×360 MPEG-1 transport stream from `testsrc2` with four I, nine P and 23 B pictures. Its path shared the former compatibility MPEG-2 transport reader, default quantization matrices, slice table, NVDEC submission and reference scheduling.

The optional VDPAU reference utility remains available for existing streams.

```sh
meson compile -C build mpeg1_vdpau_ref
./build/mpeg1_vdpau_ref input.ts output.nv12
```

## Descriptor and display

Select the MPEG-1/2 application and the MPEG-1 codec type in `SET_CONTROL_PARAMS`. The captured control is `0x20d0`. MPEG-1 takes the forward and backward motion-vector parameters from the picture header. Copy each signaled three-bit `f_code` into both axes for that direction and pass through its full-pel flag. Unused directions carry `f_code=15` in the capture. Use frame picture structure, eight-bit intra DC precision, frame prediction/DCT and linear quantizer scale. [NVDEC methods](../open-gpu-doc/classes/video/clc9b0.h) · [Shared picture descriptor](../open-gpu-doc/classes/video/nvdec_drv.h#L1148)

Bind the current surface at index 0 and the past and future references at indices 1 and 2. Present B pictures as they decode, hold the newest reference until another reference arrives, and drain the final reference at end of stream. The display path shares three VRAM allocations with decode and prediction. Both NV12 planes use the device modifier, a 640-byte pitch and UV at offset `0x3c000`. The modifier is `0x03000000004fe011` on GP106 and `0x0300000000606011` on GB205. The direct path selects layout 0 for reconstruction and references. The VDPAU capture used layout 1 internally. [Shared MPEG-2 submission and ordering](mpeg2-nvdec.md) · [EGL comparison](../tests/va_mpeg2_egl.c)

## Reference and results

FFmpeg 8.1.4 omits `.frame_params` from [the MPEG-1 VDPAU accelerator](https://github.com/FFmpeg/FFmpeg/blob/n8.1.4/libavcodec/vdpau_mpeg12.c#L103-L162). With a hardware device context, [frame pool setup](https://github.com/FFmpeg/FFmpeg/blob/n8.1.4/libavcodec/vdpau.c#L139-L180) fails before the driver receives a decoder capability query. Supplying the MPEG-2 entry’s shared callback in a debugger produced all 36 frames byte-identical to the VDPAU reference on the RTX 5070.

The separate `mpeg1_vdpau_ref` client creates a `VDP_DECODER_PROFILE_MPEG1` decoder directly and reads back the video surfaces with `VdpVideoSurfaceGetBitsYCbCr`. This reference step uses VDPAU and X11. The former direct compatibility program submitted through the NVIDIA kernel driver and presented through EGL. [VDPAU reference client](../tests/mpeg1_vdpau.c)

Tracing the dedicated client on the GTX 1060 (580.196.11, C2B0) and RTX 5070 (615.78.08, CFB0) produced 36 identical pairs of 344-byte picture setups and matching NVDEC method sequences. Both used application 1, watchdog `0x0fffffff`, control `0x20d0` and execute 0. Including the host acquire, each picture took 41 words on Pascal and 42 on Blackwell. The [channel differences](rm-portability.md#mpeg-2-on-pascal-and-blackwell) are the same as for MPEG-2.

On both GPUs all 36 native EGL renders matched the local VDPAU reference exactly in display order, including the final delayed reference. The two VDPAU NV12 files were byte-identical. The independent FFmpeg software reference matched that order with a maximum RGB channel delta of 6 against the suite limit of 8. The fixture covers the progressive 4:2:0 path at one size. It leaves D pictures, full-pel motion with the flag set, and MPEG-1-specific size and syntax boundaries for separate fixtures.
