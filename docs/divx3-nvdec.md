# Legacy DivX 3 on NVDEC

Direct MSMPEG4v3 decode remains unverified on the GeForce RTX 5070 (GB205), driver 615.78.08, NVDEC0 class CFB0. The MPEG-4 application accepted the test submissions and EGL imported the original NV12 VRAM. The first reconstructed picture was constant gray in VRAM and all 12 displayed pictures differed from FFmpeg.

## Fixture

The fixture is 640×360 at 30 fps with one I picture and eleven P pictures. FFmpeg identifies the AVI stream as `msmpeg4v3` with FourCC `DIV3`. The software reference contains 12 NV12 frames in display order.

```sh
mkdir -p build/divx3-dev
ffmpeg -v error -nostdin -y -f lavfi -i 'testsrc2=size=640x360:rate=30' \
    -frames:v 12 -an -c:v msmpeg4 -vtag DIV3 -g 12 -q:v 4 build/divx3-dev/divx3-ip.avi
ffmpeg -v error -nostdin -y -i build/divx3-dev/divx3-ip.avi \
    -pix_fmt nv12 -fps_mode passthrough -f rawvideo build/divx3-dev/divx3-ip.nv12
ffprobe -v error -select_streams v:0 -show_entries frame=pict_type \
    -of csv=p=0 build/divx3-dev/divx3-ip.avi
ffprobe -v error -select_streams v:0 -show_packets -show_entries packet=pos,size,flags \
    -of json build/divx3-dev/divx3-ip.avi
```

The probe submitted one demuxed AVI video packet per picture. For this AVI, each reported packet position points to the payload following the eight-byte AVI chunk header. The probe copied exactly the reported number of bytes and appended 16 zero bytes for the NVDEC input buffer. It bound one slice starting at offset zero and reused the previous reconstruction for P pictures. I/P submission order matches display order for this fixture.

## Hardware results

| Submission | Result |
| --- | --- |
| MPEG-4 application and descriptor, raw packets, codec selector 4 | All 12 submissions reported status `0x8` and 920 correctly decoded macroblocks. Every visible luma and chroma byte of the first NV12 reconstruction was `0x80`. All 2,764,800 visible RGB pixels differed from the FFmpeg reference across 12 native EGL displays, with a maximum channel delta of 247. |
| MPEG-4 application and descriptor, alternate input settings | Adding a VOP start code, setting the short-video-header flag, or setting `divx_flags` to 4 or 7 each produced mismatches on all 12 displays. The alternate output/reference layout setting also yielded only `0x80` in the bytes that NVDEC overwrote in the first frame’s luma and chroma allocations. |
| MPEG-1/2 application and MPEG-2 descriptor, codec selector 4 | The first picture reported status `0x3`, zero correctly decoded macroblocks and 920 in error. The first surface remained at its pre-submit fill value. |
| Standard MPEG-4 Part 2 I/P control | All 12 native EGL displays matched VDPAU exactly with the same block-linear modifier, `0x0300000000606011`. |

The VRAM readback was diagnostic. The display comparison sampled the original DMA-BUF directly. With the baseline settings, both populated planes contained only one byte value, so changing EGL's addressing cannot recover the missing image content.

The public C9B0 header encodes `DIVX3` and `MPEG4` as the same codec selector, value 4. The MPEG-2 descriptor documents a DivX 3.11 rounding field, and the MPEG-4 descriptor documents DivX rounding, padding and IDCT flags. These definitions establish historical interfaces. The firmware application and input framing required for legacy DivX 3 on the tested GPU remain unknown. NVIDIA's published desktop codec tables list MPEG-4 Part 2 Simple and Advanced Simple and VDPAU DivX 4/5 profiles. [Codec selector](../open-gpu-doc/classes/video/clc9b0.h#L141) · [Picture descriptors](../open-gpu-doc/classes/video/nvdec_drv.h#L1191) · [NVDEC application note](https://docs.nvidia.com/video-technologies/video-codec-sdk/13.1/nvdec-application-note/index.html) · [NVIDIA VDPAU profiles](https://download.nvidia.com/XFree86/Linux-x86_64/615.78.08/README/vdpausupport.html)
