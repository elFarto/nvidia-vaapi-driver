# NVIDIA Vulkan Video VP9 trace

On GeForce RTX 5070 (GB205), driver 615.78.08, class CFB0, NVIDIA's Vulkan driver decoded directly to a DMA-BUF that EGL sampled correctly. The driver used NVDEC application `0x11` (`VP9_WITH_PARSER`). The [direct implementation](vp9-nvdec.md#direct-firmware-parser-and-native-egl) subsequently verified both applications with native EGL using the captured `reserved5` field.

## Driver and capture points

The local manifest `/etc/vulkan/icd.d/nvidia_icd.json` names `libGLX_nvidia.so.0`. I resolved the device functions used by FFmpeg through `vkGetDeviceProcAddr` and used `dladdr` on the returned pointers. These offsets are relative to the loaded `libnvidia-glcore.so.615.78.08` with ELF build ID `430f37a0477a31714631a4d0b518bb024fce202f`. [NVIDIA installed components](https://download.nvidia.com/XFree86/Linux-x86_64/615.78.08/README/installedcomponents.html)

| Entry point | Offset |
| --- | --- |
| vkCreateVideoSessionKHR | `0xd38b50` |
| vkCmdDecodeVideoKHR | `0xd35ff0` |
| vkQueueSubmit2 | `0xd1e640` |
| vkCreateImage | `0xd02800` |
| vkCreateImageView | `0xd158d0` |

The ordinary 8-bit decode and independent download comparison can be repeated from the repository root after generating the moving fixtures.

```sh
mkdir -p build/vp9-vulkan
VK_DRIVER_FILES=/etc/vulkan/icd.d/nvidia_icd.json ffmpeg -v error -nostdin -y \
    -init_hw_device vulkan=nv:0 -hwaccel vulkan -hwaccel_device nv \
    -hwaccel_output_format vulkan -threads 1 -i samples/compat/vp9-inter.ivf \
    -vf hwdownload,format=nv12 -f rawvideo build/vp9-vulkan/check.nv12
cmp build/vp9-vulkan/check.nv12 samples/compat/vp9-inter.nv12
```

For 10 and 12 bits use `vp9-inter-10bit.ivf` and `vp9-inter-12bit.ivf`, download as `p010le` and `p012le`, and compare with the corresponding `.p010` and `.p012` fixtures. FFmpeg ordinarily creates optimal-tiled images. The explicit modifier, exported FD and EGL measurements below required separate instrumentation.

## From Vulkan to NVDEC

The VP9 profile query returned decode capability flags `0x1` (coincident DPB and output), 16 DPB slots, 16 maximum active reference pictures and 256-byte source offset and size alignments for each depth. FFmpeg used queue family 3 with the same image view in `dstPictureResource` and the setup reference slot. The three VP9 reference names select slots through `referenceNameSlotIndices`. [Vulkan VP9 extension](https://docs.vulkan.org/features/latest/features/proposals/VK_KHR_video_decode_vp9.html)

I extended a local copy of the RM tracer to snapshot the CA6F channel after Vulkan queue submission. The observed decoder ring had 32,768 entries. The tracer tracked changed entries and skipped the `0x0001fff0` words between packets. The driver bound CFB0 on subchannel 4, used a watchdog of `0x2fffffff`, then sent the following per-picture sequence. The captured address methods used one word per address in units of 256 bytes. [Application IDs and control bits](../open-gpu-doc/classes/video/clc9b0.h#L39) · [VP9 methods](../open-gpu-doc/classes/video/clc9b0.h#L290)

| Method offsets | Observed use |
| --- | --- |
| `0x200`, `0x400` | Application `0x11`, control `0x2051`. The low nibble is 1, with GPTIMER, error concealment and MB timer enabled. Dispatch by application ID when interpreting this trace. |
| `0x404`, `0x408` | Driver picture setup and complete coded VP9 frame including both headers. The stream prefix matched the IVF payload. The setup length matched the aligned Vulkan source range. |
| `0x430–438`, `0x474–47c` | Y and UV of LAST, GOLDEN and ALTREF. The initial keyframe bound its own destination to all three. |
| `0x424`, `0x40c` | Status buffer and picture index, starting at zero. |
| `0x5e0`, `0x5e8`, `0x5e4` | Parser picture setup, parser probability storage and previous parser setup. The latter two addresses persisted across pictures. |
| `0x5c0`, `0x5c4`, `0x5d0` | Working probabilities, context counters and tile records. The single-tile record began with little-endian 16-bit values 10 and 6. |
| `0x5c8`, `0x5cc`, `0x5d4`, `0x5d8` | Segmentation read/write and motion-vector write/read. The two motion-vector addresses swapped on consecutive pictures. |
| `0x5dc`, `0x4c8` | Filter and intra-top buffers. |
| `0x43c`, `0x480`, `0x4dc` | Destination Y and UV, then another address whose exact purpose is unknown. |
| `0x300` | Execute with payload zero, followed by semaphore signalling. |

The separate parser setup at `0x5e0` began with two little-endian 32-bit lengths. Across all 72 pictures they matched `tilesOffset - compressedHeaderOffset` and `compressedHeaderOffset - uncompressedHeaderOffset`, respectively. On the 8-bit keyframe these were 244 and 18, then 52 and 10 on the first inter picture. Byte offset `0x10` held `0x40` on both. Its meaning remains unknown. The first 8-bit packet was 11,504 bytes and the source range was 11,520. Post-submit snapshots can include firmware writes, so the snapshots alone cannot identify the producer of each field.

## Native display and reference reuse

The Vulkan format queries advertised the five uncompressed NVIDIA modifiers ending in `6011` through `6015` for combined decode destination, DPB and sampled usage with DMA-BUF export. The probe requested `VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT` with a one-element modifier list, external DMA-BUF image and allocation declarations, and dedicated memory. It queried the chosen modifier and both memory plane layouts, exported the allocation using `vkGetMemoryFdKHR`, and used the same FD on both EGL planes.

| Format | Modifier | Byte pitch Y/UV | UV offset | Native EGL RGB matches | Exact downloaded YUV matches |
| --- | --- | ---: | ---: | ---: | ---: |
| NV12 | `0x0300000000606011` | 640 | `0x40000` | 24/24 | 24/24 |
| P010 | `0x0300000000606011` | 1280 | `0x80000` | 24/24 | 24/24 |
| P012 | `0x0300000000606011` | 1280 | `0x80000` | 24/24 | 24/24 |

For all 72 pictures the address returned by `vkGetImageViewAddressNVX` matched the NVDEC slot 3 luma address. Slot 3 chroma matched that address plus the reported UV offset. All 66 inter pictures bound a previously written luma address as LAST. For example, one NV12 keyframe used `0xdf3c030000` and `0xdf3c070000`. The next submission read that pair in slots 0–2 and wrote `0xdf3bfd0000` and `0xdf3c010000`. [Vulkan image-view address query](https://docs.vulkan.org/refpages/latest/refpages/source/vkGetImageViewAddressNVX.html)

The comparison waited for the decode queue to idle, then sampled the exported image with the former compatibility native external-texture shader against a linear libvpx reference. Only the test's comparison mask needed readback. A separate Vulkan download checked full sample precision. The probe used these simple moving fixtures where each coded picture is displayed in order. It did not exercise external queue ownership transfers, asynchronous presentation, scanout or hidden pictures. The address match and successful direct import show that a separate output allocation and client-side detiling are unnecessary on this path.

## Differences from the kernel-only path

The common descriptor still used KBL, `gob_height=0`, 640-sample strides, and byte `0x43` values 0, 3 and 6 for 8, 10 and 12 bits. Forcing modifier `0x0300000000606014` on NV12 changed descriptor byte `0x40` from `0x01` to `0x0d` (KBL with `gob_height=3`). All 24 Vulkan downloads still matched. The explicit EGL comparison above used the two-GOB modifier. [Public picture structure](../open-gpu-doc/classes/video/nvdec_drv.h#L579)

In isolated builds of application 9, changing the extension byte at `0x108` from `0x06` to Vulkan's `0x41`, adopting Vulkan's UV offsets alone, or using those offsets with control `0x2051` each reproduced the baseline EGL mismatch counts of 1,495,326, 597,106 and 634,002 pixels respectively across the three depths. A subsequent direct test isolated the native layout selection to byte `0xeb` (`reserved5`), with values 9 for NV12 and 2 for P010/P012.

Local experimental code and logs are under the ignored `build/vp9-vulkan/` directory. The `view-*-pb.log` and `view-*.log` pairs record the address correlation. The `egl-*.log` files and `egl-summary.log` record native comparisons. The temporary tracer tracks pending decodes per thread and updates its view-to-image mapping when FFmpeg recycles a view handle.
