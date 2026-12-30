# [Linux Vulkan] Explicit DRM plane offset falls outside reported image memory requirements on RTX 5070 (620.85.02)

On an RTX 5070, `vkCreateImage` accepts a single-plane DRM modifier image
with an explicit byte offset of **245,760**. The driver returns that same
offset from `vkGetImageSubresourceLayout`, but `vkGetImageMemoryRequirements2`
reports that the entire image requires only **122,880 bytes**. The first
byte of the plane is already beyond the reported allocation size.

Could NVIDIA confirm whether this layout is supported and investigate the
discrepancy between the two queries? The attached [repro.c.txt](repro.c.txt)
reproduces it using Vulkan alone. It creates images and queries metadata.
It never imports an FD, allocates or binds image memory, or submits GPU work.

## Environment

- NVIDIA GeForce RTX 5070, Linux driver 620.85.02
- Fedora 44 x86-64, kernel 7.3.8-200.fc44.x86_64
- Vulkan loader, headers and Khronos validation layers 1.4.341.0
- Application requests Vulkan 1.2 and enables `VK_EXT_image_drm_format_modifier`,
  `VK_KHR_external_memory_fd` and `VK_EXT_external_memory_dma_buf`.

## Steps to reproduce

Build with a C11 compiler, Vulkan headers and the Vulkan loader. No video
file, window system, VA-API driver, mpv or libplacebo is needed.

```sh
cc -std=c11 -Wall -Wextra -x c repro.c.txt -o repro -lvulkan
./repro
# Optional second run with the Khronos validation layer installed
VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation ./repro
```

The test selects the first NVIDIA Vulkan 1.2 device and checks that the
device advertises modifier `0x0300000000606011` for a single memory plane
with sampled-image support. It checks image format support for each case
before calling `vkCreateImage`. Exit 1 indicates a discrepancy, 0 indicates
none detected, and 2 indicates a setup or API failure.

The image represents the UV plane of a 640×360 NV12 surface, viewed as
a standalone 320×180 `VK_FORMAT_R8G8_UNORM` image. The pitch is 640 bytes.
The original luma plane occupies 384 padded rows, so UV starts at
640 × 384 = 245,760 bytes. The test uses a non-disjoint image, one mip
level, one array layer and `VK_IMAGE_USAGE_SAMPLED_BIT`.

For each pair of images, the only change is
`VkImageDrmFormatModifierExplicitCreateInfoEXT::pPlaneLayouts[0].offset`.
The first pair includes `VkExternalMemoryImageCreateInfo` with
`VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT`. The second pair omits
that structure. Both pairs query `VK_IMAGE_ASPECT_MEMORY_PLANE_0_BIT_EXT`.

## Actual result

Both runs exited 1 with identical output and no validation messages.
The end column is the returned offset plus the returned plane size,
exclusive. The dedicated column shows requires/prefers.

```text
NVIDIA GeForce RTX 5070, driverVersion=0x9b154080
R8G8_UNORM 320x180 modifier=0x0300000000606011 planes=1
DMA_BUF=1 externalMemoryFeatures=0x7
input=0 offset=0 pitch=640 size=122880 end=122880 required=122880 dedicated=0/0 OK
input=245760 offset=245760 pitch=640 size=122880 end=368640 required=122880 dedicated=0/0 OUTSIDE
DMA_BUF=0 externalMemoryFeatures=0x0
input=0 offset=0 pitch=640 size=122880 end=122880 required=122880 dedicated=0/0 OK
input=245760 offset=0 pitch=640 size=122880 end=122880 required=122880 dedicated=0/0 OFFSET_CHANGED
```

With DMA-BUF enabled, the returned plane spans [245760, 368640), while
the reported memory requirement covers only [0, 122880). With external
memory omitted, creation still succeeds but the returned offset changes
from the requested 245760 to 0. Both zero-offset controls behave as expected.

## Expected result

For an accepted explicit layout, I would expect the returned offset to
match the requested offset and the reported image memory requirement to
cover the entire returned plane range. In this example that would require
at least 368,640 bytes. If this combination of modifier and offset is
unsupported, I would expect image creation to return
`VK_ERROR_INVALID_DRM_FORMAT_MODIFIER_PLANE_LAYOUT_EXT`.

The Vulkan specification describes [explicit plane layout validation](https://docs.vulkan.org/spec/latest/chapters/resources.html#VkImageDrmFormatModifierExplicitCreateInfoEXT),
defines the [offset relative to the image base for a non-disjoint image](https://docs.vulkan.org/refpages/latest/refpages/source/VkSubresourceLayout.html),
and defines [the allocation size required for the resource](https://docs.vulkan.org/refpages/latest/refpages/source/VkMemoryRequirements.html).

## Playback context

I found this while investigating corrupted chroma in mpv 0.41.0 with
libplacebo 7.360.1. Vulkan playback was corrupted at 640×360, 1920×1080
and 3840×2160 when Y and UV were imported as separate images from one
DMA-BUF. EGL displayed the same surfaces correctly. Exporting two separate
objects with zero offsets restored correct colours in Vulkan.

The metadata test isolates the query discrepancy. It does not establish
that this discrepancy causes the rendering problem. In particular, the
external memory feature mask includes DEDICATED_ONLY, while the per-image
dedicated requirements query returns false for both fields. No allocation
or binding decision depends on those flags in this reproducer.
