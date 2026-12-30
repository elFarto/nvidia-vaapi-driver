# Shared DMA-BUF modifiers at 284×160

On the RTX 5070 (GB205, CFB0, Linux 615.78.08), use the existing
**NVDEC `gob_height = 0`, DRM modifier `0x0300000000606011` on both planes**
for this size. All nine codecs passed. The largest shared setting verified
at this size was 16 GOBs. These are measurements on one device and driver.

## Native EGL results

The 284×160 luma plane has 160 rows and the 142×80 interleaved chroma
plane has 80. The block height below is in rows of each plane. The
[NVDEC descriptor](../open-gpu-doc/classes/video/nvdec_drv.h) uses a
zero-based code starting at two GOBs. The low nibble of the DRM modifier
and NVKMS `log2GobsPerBlock.y` use the log base two of the GOB count.

| NVDEC code | GOBs | Rows | Shared DRM modifier | Cases passing |
|---:|---:|---:|---|---:|
| 0 | 2 | 16 | `0x0300000000606011` | 14/14 |
| 1 | 4 | 32 | `0x0300000000606012` | 14/14 |
| 2 | 8 | 64 | `0x0300000000606013` | 14/14 |
| 3 | 16 | 128 | `0x0300000000606014` | 14/14 |
| 4 | 32 | 256 | `0x0300000000606015` | 0/14 |

All imports succeeded. At 32 GOBs, sampling gave incorrect pixels.
Changing **only the decoded EGL image height** to 256 still failed all
14 cases. At 258 all 14 passed. The linear reference, viewport and
comparison stayed 284×160. The test allocated enough space for the padded
views. This is a diagnostic, not a recommendation to report a larger image.

The boundary is consistent with EGL reducing the effective block height
when a plane fits in half a block. At 256 the chroma plane has 128 rows,
at 258 it has 129. At the real height of 160, chroma fits in 128 rows
but luma does not. This would explain the failure with 32 GOBs and
success with 16. The internal addressing decision was not observed.
A separate H.264 trial with 32 GOBs for Y and 16 for UV in EGL still
failed. The issue can occur with a single VRAM allocation without CUDA.

## Test conditions

An isolated build of the former compatibility suite used one VRAM DMA-BUF per
reconstruction for NVDEC, references and native EGL import. It also routed
MPEG-2 and moving AV1 through the native comparator. Both planes used the
same fd, pitch and modifier. The experiment used generous padding to
isolate block height from allocation size. NV12 used 320 bytes per row
and UV offset `0x28000`. P010 and P012 used 576 bytes per row and offset
`0x50000`. The visible width was always 284. VP8 used 288 for the
macroblock-aligned descriptor width. HEVC had a 288-wide coded picture
with a right conformance crop.

The former compatibility EGL comparator sampled native YUV and a
linear reference with the same color hints. Every passing run matched all
295 displayed frames at rounded 8-bit RGB precision. This checks display
layout and does not certify every low bit of P010 or P012.

| Codec | Native formats | Displayed frames per run | Reference |
|---|---|---:|---|
| MPEG-1 | NV12 | 36 | VDPAU |
| MPEG-2 | NV12 | 36 I/P + 36 I/P/B | VDPAU |
| MPEG-4 Part 2 | NV12 | 12 I/P + 16 I/P/B | VDPAU |
| H.264 | NV12 | 12 | FFmpeg |
| HEVC | NV12 | 12 | FFmpeg |
| VC-1 Advanced | NV12 | 1 intra + 2 skipped | FFmpeg |
| VP8 | NV12 | 12 | libvpx |
| VP9 with firmware parser | NV12, P010, P012 | 24 each | libvpx |
| AV1 | NV12, P010 | 24 each | dav1d |

The moving fixtures follow the [generator](../tests/fixtures/media.py) at
284×160. VC-1 used a synthetic DC pattern with independently varying
luma and chroma, adapted from the FATE sequence and entry headers. It
does not exercise coded P pictures at this size. A separate 284×160
view of the original 320×240 VC-1 stream also passed at 2 and 16 GOBs
and failed at 32.

**Additional VP9 10-bit failure.** The passing P010 stream used a keyframe
interval of 8. With the original interval of 12, the first 18 frames
matched and the final six differed by 12,815 rendered pixels in total at
each of 2, 4, 8 and 16 GOBs. The host parser reproduced the failure at
2 GOBs. FFmpeg's CUDA hardware decode matched libvpx byte for byte.
The [current VA regression](vp9-nvdec.md) matched all 24 frames on the
RTX 5070 with a newly generated GOP-12 stream. Recheck the original bytes
before closing the historical discrepancy. It was independent of the
observed 32-GOB cutoff.

## Separate EGL images from one DMA-BUF

For VA DRM PRIME 2, keep `num_objects = 1` and store the fd, allocation
size and modifier once in `objects[0]`. All plane object indices are zero.
Keep the surface fourcc and visible dimensions unchanged. With composed
layers, describe one two-plane layer. With separate layers, describe two
one-plane layers using the same pitch and offset values as before.

| Surface | Layer 0, 284×160 | Layer 1, 142×80 | Byte pitch of each | Offsets |
|---|---|---|---:|---|
| NV12 | DRM_FORMAT_R8 | DRM_FORMAT_RG88 | 320 | 0, 0x28000 |
| P010, P012 | DRM_FORMAT_R16 | DRM_FORMAT_RG1616 | 576 | 0, 0x50000 |

The separate-image experiment bound the same fd to two EGLImages and
sampled each with nearest filtering. Both the 2- and 16-GOB settings
matched all 295 frames at full sample precision, including UV order.
At 32 GOBs all 14 cases failed, with the first mismatch in chroma.
The GR88 example in the installed libva va_drmcommon.h differs from
this driver's working format. NVIDIA EGL rejected GR88 and GR1616 on
the chroma import with EGL_BAD_MATCH. The RG formats match the existing
NVIDIA VA-API driver's choice. Check other consumers separately.

See [client-allocated DMA-BUF import](nvdec-client-import.md) for the reverse direction, including the Chromium legacy PRIME limitation.
